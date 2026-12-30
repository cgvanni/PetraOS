/* file32_volume.c -- paths, the volumes C: (with UEFI boot ramdisk fallback
 * mounted transparently at C:\PetraOS\system\) and W: behind one VFS, plus program images.
 */
#include "file32_int.h"
#include "fs_util.h"
#include "gui.h"
#include "petra_dev_abi.h"

#define IMG_MAX (512ull << 20) /* largest program file on a disk  */
#define NIMG    128

/* ------------------------------------------------------------- paths */

static int is_sep(char c) { return c == '\\' || c == '/'; }
static int is_exro_drive(char c) { return c >= 'D' && c <= 'K'; }

const char *vfs_cwd(void) { return g_proc && g_proc->file_state ? FS_->cwd : shell_cwd(); }

int vfs_full_base(const char *cwd, const char *in, char *out)
{
    char drive = cwd[0];
    usize n = 3;

    if (in[0] == '\\' && in[1] == '\\' && (in[2] == '?' || in[2] == '.') && in[3] == '\\') {
        in += 4; /* "\\?\C:\..." */
    }

    if (in[0] && in[1] == ':') {
        drive = up(in[0]);
        in += 2;

        if (drive != 'C' && drive != 'W' && !is_exro_drive(drive)) {
            return 0;
        }
    }

    if (!is_sep(*in) && drive == cwd[0]) { /* relative to the current directory */
        n = kstrlcpy(out, cwd, VFS_PATH);
    }

    out[0] = drive;
    out[1] = ':';
    out[2] = '\\';
    for (;;) {
        usize len = 0;
        while (is_sep(*in)) {
            in++;
        }

        if (!*in) {
            break;
        }

        while (in[len] && !is_sep(in[len])) {
            len++;
        }

        if (len == 2 && in[0] == '.' && in[1] == '.') {
            while (n > 3 && out[n - 1] != '\\') {
                n--; /* drop the last component */
            }

            if (n > 3) {
                n--;
            }
        } else if (!(len == 1 && in[0] == '.')) {
            if (n + len + 2 > VFS_PATH) {
                return 0;
            }

            if (n > 3) {
                out[n++] = '\\';
            }

            memcpy(out + n, in, len);
            n += len;
        }

        in += len;
    }
    out[n] = 0;
    return 1;
}

int vfs_full(const char *in, char *out) { return vfs_full_base(vfs_cwd(), in, out); }

/* Split a full path at its last component: dir[VFS_PATH] gets the directory;
   returns the component inside `full` ("" for a root). */
const char *split(const char *full, char *dir)
{
    usize n = kstrlen(full), i = n;
    while (i > 3 && full[i - 1] != '\\') {
        i--;
    }
    memcpy(dir, full, i);
    dir[i > 3 ? i - 1 : 3] = 0;
    return full + i;
}

/* --------------------------------------------- the volumes as one */

/* The UEFI boot ramdisk (g_boot.files[], g_boot.dirs[], g_boot.sub[]) is mounted
   transparently as a read-only fallback under C:\PetraOS\system\. Real files on
   C:\PetraOS\system\ (exFAT) always take priority over the ramdisk. */

#define SYS_RAM_DIR     "C:\\PetraOS\\system"
#define RAM_COOKIE_BIT  (1ull << 63)
#define VIRT_COOKIE_BIT (1ull << 62)
#define TX_COOKIE_BIT   (1ull << 61)

/* Returns the relative path inside C:\PetraOS\system (e.g. "" for the dir itself,
   "cmd.exe" for C:\PetraOS\system\cmd.exe), or NULL if `full` is outside it. */
static const char *sys_ram_rel(const char *full)
{
    if (!full || up(full[0]) != 'C' || full[1] != ':' || full[2] != '\\') {
        return NULL;
    }

    if (kstrnicmp(full + 3, "PetraOS\\system", 14) != 0) {
        return NULL;
    }

    if (full[17] == 0) {
        return "";
    }

    if (full[17] == '\\') {
        return full + 18;
    }

    return NULL;
}

/* 1 for ai.cfg: it holds the API key, and what the assistant is told and allowed to do. */
static int is_ai_cfg(const char *full)
{
    return kstricmp(full + 3, "PetraOS\\config\\ai.cfg") == 0 || kstricmp(full + 3, "ai.cfg") == 0;
}

/* 1 if `full` (normalized VFS path) is protected against ring-3 mutation:
   C:\PetraOS\system\*, C:\PetraOS\kexec\*, C:\PetraOS\dev.key, C:\.__dev_tmp.bin,
   or any *.efi kernel image on C: (CON-1 / CFG-2 / CFG-8 / SEC-2). */
static int is_sys_protected(const char *full)
{
    if (!full || up(full[0]) != 'C' || full[1] != ':' || full[2] != '\\') {
        return 0;
    }

    if (sys_ram_rel(full) != NULL) {
        return 1;
    }

    if (kstrnicmp(full + 3, "PetraOS\\kexec", 13) == 0 && (full[16] == 0 || full[16] == '\\')) {
        return 1;
    }

    if (kstrnicmp(full + 3, "PetraOS\\dev.key", 15) == 0 && (full[18] == 0 || full[18] == '\\')) {
        return 1;
    }

    if (kstricmp(full + 3, ".__dev_tmp.bin") == 0) {
        return 1;
    }

    if (kstrnicmp(full + 3, "PetraOS\\dpapi.key", 17) == 0 && (full[20] == 0 || full[20] == '\\')) {
        return 1;
    }

    if (kstricmp(full + 3, "PetraOS\\.__dpapi_tmp.key") == 0) {
        return 1;
    }

    if (kstricmp(full + 3, "PetraOS\\config\\privacy.cfg") == 0 &&
        !(g_proc && proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY))) {
        return 1;
    }

    /* Kernel-owned NTFS startup consent record: no ring-3 process (not even Settings) may write it.
     */
    if (kstricmp(full + 3, "PetraOS\\config\\ntfs.cfg") == 0 ||
        kstricmp(full + 3, "PetraOS\\config\\.__ntfs_tmp.cfg") == 0) {
        return 1;
    }

    if (is_ai_cfg(full) && !(g_proc && (proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY) ||
                                        proc_has_trust_cap(g_proc, TRUST_CAP_AGENT)))) {
        return 1;
    }

    usize flen = kstrlen(full);
    if (flen >= 7 && kstricmp(full + flen - 4, ".efi") == 0) {
        return 1;
    }

    return 0;
}

int vfs_ring3_may_delete(const char *full)
{
    if (!full || up(full[0]) != 'C' || full[1] != ':' || full[2] != '\\' || !full[3]) {
        return 0;
    }

    if (is_sys_protected(full)) {
        return 0;
    }

    return 1;
}

/* 1 if `full` is also protected against ring-3 reads (SEC-5: dev.key credential,
   SEC-2: in-flight Dev Mode PUT staging file). */
static int is_sys_read_protected(const char *full)
{
    if (!full || up(full[0]) != 'C' || full[1] != ':' || full[2] != '\\') {
        return 0;
    }

    if (kstrnicmp(full + 3, "PetraOS\\dev.key", 15) == 0 && (full[18] == 0 || full[18] == '\\')) {
        return 1;
    }

    if (kstricmp(full + 3, ".__dev_tmp.bin") == 0) {
        return 1;
    }

    if (kstrnicmp(full + 3, "PetraOS\\dpapi.key", 17) == 0 && (full[20] == 0 || full[20] == '\\')) {
        return 1;
    }

    if (kstricmp(full + 3, "PetraOS\\.__dpapi_tmp.key") == 0) {
        return 1;
    }

    if (is_ai_cfg(full) && !(g_proc && (proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY) ||
                                        proc_has_trust_cap(g_proc, TRUST_CAP_AGENT) ||
                                        proc_has_trust_cap(g_proc, TRUST_CAP_AICFG)))) {
        return 1;
    }

    return 0;
}

/* 1 if `full` is C:\PetraOS or its config folder itself (protects against ring-3
   rename/delete swap of the parent directory containing system\, dev.key and ai.cfg). */
static int is_petraos_root(const char *full)
{
    return full && up(full[0]) == 'C' && full[1] == ':' && full[2] == '\\' &&
           (kstricmp(full + 3, "PetraOS") == 0 || kstricmp(full + 3, "PetraOS\\config") == 0);
}

int vfs_is_sys_protected(const char *full)
{
    return is_sys_protected(full) || is_petraos_root(full);
}

/* ---------------------------------------------------- privacy path tags */
#define MAX_PRIV_PFX 16
static int s_priv_nvme = 1; /* W:\* protected by default (configurable in Settings -> Security) */
static int s_priv_private = 1;  /* C:\private protected by default */
static int s_tx_enabled = 1;    /* transactional sandboxes (tx run) enabled by default */
static int s_mount_windows = 0; /* W: NTFS drive mount at startup: OFF by default */
static char s_priv_pfx[MAX_PRIV_PFX][VFS_PATH];
static int s_npriv_pfx;
static KMutex s_priv_cfg_mtx;

int privacy_tx_enabled(void) { return s_tx_enabled; }
int privacy_mount_windows(void) { return s_mount_windows; }

static int path_prefix_match(const char *full, const char *pfx)
{
    usize plen = kstrlen(pfx);
    if (!plen) {
        return 0;
    }

    for (usize i = 0; i < plen; i++) {
        if (!full[i] || fs_upcase_u16((u8)full[i]) != fs_upcase_u16((u8)pfx[i])) {
            return 0;
        }
    }

    if (plen == 3 && pfx[1] == ':' && pfx[2] == '\\') {
        return 1;
    }

    return full[plen] == 0 || full[plen] == '\\';
}

int privacy_is_path(const char *full)
{
    if (!full || !full[0]) {
        return 0;
    }

    if (s_priv_nvme && up(full[0]) == 'W' && full[1] == ':') {
        return 1;
    }

    if (s_priv_private && up(full[0]) == 'C' && full[1] == ':' && full[2] == '\\' &&
        kstrnicmp(full + 3, "private", 7) == 0 && (full[10] == 0 || full[10] == '\\')) {
        return 1;
    }

    for (int i = 0; i < s_npriv_pfx; i++) {
        if (path_prefix_match(full, s_priv_pfx[i])) {
            return 1;
        }
    }
    return 0;
}

void privacy_mark_proc(Process *p, const char *full)
{
    if (!p || !full || !privacy_is_path(full)) {
        return;
    }

    if (!p->net_blocked) {
        p->net_blocked = 1;
        kstrlcpy(p->privacy_reason, full, sizeof p->privacy_reason);
        kprintf("privacy: %s (pid %u) read private path %s -> outbound network blocked\n", p->name,
                p->pid, p->privacy_reason);
    }

    file32_pipe_mark_client_privacy(p->pid, p->privacy_reason);
}

int privacy_add_prefix(const char *prefix)
{
    char norm[VFS_PATH];

    if (!prefix || !*prefix || !vfs_full(prefix, norm)) {
        return 0;
    }

    usize len = kstrlen(norm);
    while (len > 3 && norm[len - 1] == '\\') {
        norm[--len] = 0;
    }
    for (int i = 0; i < s_npriv_pfx; i++) {
        if (!kstricmp(s_priv_pfx[i], norm)) {
            return 1;
        }
    }

    if (s_npriv_pfx >= MAX_PRIV_PFX) {
        return 0;
    }

    kstrlcpy(s_priv_pfx[s_npriv_pfx++], norm, VFS_PATH);
    return 1;
}

int privacy_remove_prefix(const char *prefix)
{
    char norm[VFS_PATH];

    if (!prefix || !*prefix || !vfs_full(prefix, norm)) {
        return 0;
    }

    usize len = kstrlen(norm);
    while (len > 3 && norm[len - 1] == '\\') {
        norm[--len] = 0;
    }
    for (int i = 0; i < s_npriv_pfx; i++) {
        if (!kstricmp(s_priv_pfx[i], norm)) {
            for (int j = i; j + 1 < s_npriv_pfx; j++) {
                kstrlcpy(s_priv_pfx[j], s_priv_pfx[j + 1], VFS_PATH);
            }
            s_npriv_pfx--;
            return 1;
        }
    }
    return 0;
}

static void ntfs_load_consent_cfg(void)
{
    int mount_win = 0;

    if (fs_mounted()) {
        char buf[512];

        i64 sz = vfs_read_file("C:\\PetraOS\\config\\ntfs.cfg", buf, sizeof(buf) - 1);
        if (sz > 0) {
            buf[sz] = 0;
            i64 pos = 0;

            if (sz >= 3 && (u8)buf[0] == 0xEF && (u8)buf[1] == 0xBB && (u8)buf[2] == 0xBF) {
                pos = 3;
            }

            while (pos < sz) {
                i64 start = pos;
                while (pos < sz && buf[pos] != '\r' && buf[pos] != '\n') {
                    pos++;
                }
                i64 end = pos;
                while (pos < sz && (buf[pos] == '\r' || buf[pos] == '\n')) {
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
                usize len = (usize)(end - start);
                const char *eq = NULL;
                for (usize i = 0; i < len; i++) {
                    if (s[i] == '=') {
                        eq = s + i;
                        break;
                    }
                }

                if (!eq) {
                    continue;
                }

                usize klen = (usize)(eq - s);
                const char *v = eq + 1;
                usize vlen = (usize)((s + len) - v);
                while (klen > 0 && (s[klen - 1] == ' ' || s[klen - 1] == '\t')) {
                    klen--;
                }
                while (vlen > 0 && (*v == ' ' || *v == '\t')) {
                    v++;
                    vlen--;
                }
                while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) {
                    vlen--;
                }

                if (klen == 13 && !kstrnicmp(s, "mount_windows", 13)) {
                    mount_win = (vlen > 0 && (v[0] == '1' || v[0] == 't' || v[0] == 'T' ||
                                              v[0] == 'y' || v[0] == 'Y'))
                                    ? 1
                                    : 0;
                }
            }
        }
    }

    s_mount_windows = mount_win;
}

static int ntfs_save_consent_cfg(int enable)
{
    if (!fs_mounted()) {
        return 0;
    }

    kmutex_lock(&s_priv_cfg_mtx);
    (void)fs_mkdir("\\PetraOS");
    (void)fs_mkdir("\\PetraOS\\config");
    char buf[160];
    usize pos =
        (usize)ksnprintf(buf, sizeof buf,
                         "# PetraOS kernel-owned NTFS (W:) startup consent (do not edit)\r\n"
                         "mount_windows=%d\r\n",
                         enable ? 1 : 0);

    FsFile *f = NULL;
    if (fs_open("\\PetraOS\\config\\.__ntfs_tmp.cfg", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &f) !=
            FS_OK ||
        !f) {
        kmutex_unlock(&s_priv_cfg_mtx);
        return 0;
    }

    i64 wr = fs_write(f, 0, buf, pos);
    fs_close(f);

    if (wr != (i64)pos || fs_sync() != FS_OK) {
        (void)fs_remove("\\PetraOS\\config\\.__ntfs_tmp.cfg");
        kmutex_unlock(&s_priv_cfg_mtx);
        return 0;
    }

    FsStat st;

    if (fs_stat("\\PetraOS\\config\\ntfs.cfg", &st) == FS_OK &&
        fs_remove("\\PetraOS\\config\\ntfs.cfg") != FS_OK) {
        (void)fs_remove("\\PetraOS\\config\\.__ntfs_tmp.cfg");
        kmutex_unlock(&s_priv_cfg_mtx);
        return 0;
    }

    if (fs_rename("\\PetraOS\\config\\.__ntfs_tmp.cfg", "\\PetraOS\\config\\ntfs.cfg") != FS_OK) {
        (void)fs_remove("\\PetraOS\\config\\.__ntfs_tmp.cfg");
        kmutex_unlock(&s_priv_cfg_mtx);
        return 0;
    }

    s_mount_windows = enable ? 1 : 0;
    int synced = (fs_sync() == FS_OK);
    kmutex_unlock(&s_priv_cfg_mtx);
    return synced;
}

static int ntfs_clear_consent_cfg(void)
{
    if (!fs_mounted()) {
        s_mount_windows = 0;
        return 1;
    }

    FsStat st;

    if (!s_mount_windows && fs_stat("\\PetraOS\\config\\ntfs.cfg", &st) != FS_OK) {
        return 1;
    }

    return ntfs_save_consent_cfg(0);
}

void privacy_reload_cfg(void)
{
    int nvme = 1, priv = 1, tx_en = 1;
    char pfxs[MAX_PRIV_PFX][VFS_PATH];
    int npfx = 0;

    kmutex_lock(&s_priv_cfg_mtx);

    if (fs_mounted()) {
        char *buf = (char *)pages_alloc(2, 0);
        if (!buf) {
            /* Keep existing in-memory policy on transient OOM rather than wiping custom paths. */
            kmutex_unlock(&s_priv_cfg_mtx);
            return;
        }

        i64 sz = vfs_read_file("C:\\PetraOS\\config\\privacy.cfg", buf, 2u * PAGE_SIZE - 1u);
        if (sz > 0) {
            buf[sz] = 0;
            i64 pos = 0;

            if (sz >= 3 && (u8)buf[0] == 0xEF && (u8)buf[1] == 0xBB && (u8)buf[2] == 0xBF) {
                pos = 3;
            }

            while (pos < sz) {
                i64 start = pos;
                while (pos < sz && buf[pos] != '\r' && buf[pos] != '\n') {
                    pos++;
                }
                i64 end = pos;
                while (pos < sz && (buf[pos] == '\r' || buf[pos] == '\n')) {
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
                usize len = (usize)(end - start);
                const char *eq = NULL;
                for (usize i = 0; i < len; i++) {
                    if (s[i] == '=') {
                        eq = s + i;
                        break;
                    }
                }

                if (!eq) {
                    continue;
                }

                usize klen = (usize)(eq - s);
                const char *v = eq + 1;
                usize vlen = (usize)((s + len) - v);
                while (klen > 0 && (s[klen - 1] == ' ' || s[klen - 1] == '\t')) {
                    klen--;
                }
                while (vlen > 0 && (*v == ' ' || *v == '\t')) {
                    v++;
                    vlen--;
                }
                while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) {
                    vlen--;
                }

                if (klen == 12 && !kstrnicmp(s, "protect_nvme", 12)) {
                    nvme = (vlen > 0 && (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' ||
                                         v[0] == 'Y'))
                               ? 1
                               : 0;
                } else if (klen == 15 && !kstrnicmp(s, "protect_private", 15)) {
                    priv = (vlen > 0 && (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' ||
                                         v[0] == 'Y'))
                               ? 1
                               : 0;
                } else if (klen == 10 && !kstrnicmp(s, "sandbox_tx", 10)) {
                    tx_en = (vlen > 0 && (v[0] == '1' || v[0] == 't' || v[0] == 'T' ||
                                          v[0] == 'y' || v[0] == 'Y'))
                                ? 1
                                : 0;
                } else if (klen == 4 && !kstrnicmp(s, "path", 4) && vlen > 0 && vlen < VFS_PATH &&
                           npfx < MAX_PRIV_PFX) {
                    char raw[VFS_PATH], norm[VFS_PATH];
                    memcpy(raw, v, vlen);
                    raw[vlen] = 0;

                    if (vfs_full(raw, norm)) {
                        usize nl = kstrlen(norm);
                        while (nl > 3 && norm[nl - 1] == '\\') {
                            norm[--nl] = 0;
                        }
                        int dup = 0;
                        for (int k = 0; k < npfx; k++) {
                            if (!kstricmp(pfxs[k], norm)) {
                                dup = 1;
                                break;
                            }
                        }

                        if (!dup) {
                            kstrlcpy(pfxs[npfx++], norm, VFS_PATH);
                        }
                    }
                }
            }
        }

        pages_free(buf, 2);
    }

    s_priv_nvme = nvme;
    s_priv_private = priv;
    s_tx_enabled = tx_en;
    s_npriv_pfx = npfx;
    for (int i = 0; i < npfx; i++) {
        kstrlcpy(s_priv_pfx[i], pfxs[i], VFS_PATH);
    }
    ntfs_load_consent_cfg();
    kmutex_unlock(&s_priv_cfg_mtx);
    desktop_tx_changed();
}

u64 PetraNtfsStatus(u64 *a)
{
    (void)a;
    u64 st = 0;

    if (ntfs_mounted()) {
        st |= PETRA_NTFS_STATUS_MOUNTED;
    }

    if (disk_has_ntfs_candidate()) {
        st |= PETRA_NTFS_STATUS_CANDIDATE;
    }

    if (s_mount_windows) {
        st |= PETRA_NTFS_STATUS_ALWAYS;
    }

    return st;
}

u64 PetraNtfsPromptMount(u64 *a)
{
    (void)a;

    /* Only untainted built-in Files or Settings (not sandboxed) handling genuine local
       hardware input on their focused window may invoke the consent prompt. */
    if (!g_proc || !g_proc->trusted_ramdisk || g_proc->tainted_code || g_proc->tx_id ||
        (kstricmp(g_proc->name, "files.exe") != 0 && kstricmp(g_proc->name, "settings.exe") != 0)) {
        return PETRA_NTFS_PROMPT_DENIED;
    }

    if (!g_gui || !wm_caller_has_hw_input(g_proc)) {
        return PETRA_NTFS_PROMPT_DENIED;
    }

    if (ntfs_mounted()) {
        return PETRA_NTFS_PROMPT_MOUNTED;
    }

    if (desktop_secure_prompt_active()) {
        return PETRA_NTFS_PROMPT_DENIED;
    }

    static const int ids[3] = {1, 3, 2};
    static const char *const labels[3] = {"Just this time", "Always", "Cancel"};
    const char *body = s_priv_nvme ? "Let PetraOS mount your NTFS (Windows) drive?\n"
                                     "Strictly read-only - no write capability.\n"
                                     "Programs reading W: are blocked from external network access."
                                   : "Let PetraOS mount your NTFS (Windows) drive?\n"
                                     "Strictly read-only - no write capability.\n"
                                     "Warning: W: network blocking is currently OFF in Settings.";
    int ans = gui_msgbox_secure("Windows drive (W:)", body, ids, labels, 3, 2, g_proc);

    if (ans == 1) {
        return ntfs_init() ? PETRA_NTFS_PROMPT_MOUNTED : PETRA_NTFS_PROMPT_NOT_FOUND;
    }

    if (ans == 3) {
        if (!ntfs_init()) {
            return PETRA_NTFS_PROMPT_NOT_FOUND;
        }

        if (!ntfs_save_consent_cfg(1)) {
            return PETRA_NTFS_PROMPT_SAVE_FAILED;
        }

        return PETRA_NTFS_PROMPT_MOUNTED;
    }

    return PETRA_NTFS_PROMPT_CANCELLED;
}

u64 PetraNtfsDisable(u64 *a)
{
    (void)a;

    if (!g_proc || !proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY)) {
        return PETRA_NTFS_DISABLE_DENIED;
    }

    int save_ok = ntfs_clear_consent_cfg();
    int unmounted = ntfs_unmount();

    if (!save_ok) {
        return PETRA_NTFS_DISABLE_SAVE_FAILED;
    }

    return unmounted ? PETRA_NTFS_DISABLE_OFF : PETRA_NTFS_DISABLE_BUSY;
}

void privacy_cmd(const char *arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) {
        arg++;
    }

    if (arg && kstrnicmp(arg, "nvme", 4) == 0 && (arg[4] == ' ' || arg[4] == '\t')) {
        const char *p = arg + 5;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (kstricmp(p, "on") == 0 || kstricmp(p, "1") == 0) {
            s_priv_nvme = 1;
            kprintf("privacy: NVMe drive (W:\\*) protection ON\n");
        } else if (kstricmp(p, "off") == 0 || kstricmp(p, "0") == 0) {
            s_priv_nvme = 0;
            kprintf("privacy: NVMe drive (W:\\*) protection OFF\n");
        } else {
            kprintf("usage: privacy nvme <on|off>\n");
        }

        return;
    }

    if (arg && kstrnicmp(arg, "private", 7) == 0 && (arg[7] == ' ' || arg[7] == '\t')) {
        const char *p = arg + 8;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (kstricmp(p, "on") == 0 || kstricmp(p, "1") == 0) {
            s_priv_private = 1;
            kprintf("privacy: C:\\private protection ON\n");
        } else if (kstricmp(p, "off") == 0 || kstricmp(p, "0") == 0) {
            s_priv_private = 0;
            kprintf("privacy: C:\\private protection OFF\n");
        } else {
            kprintf("usage: privacy private <on|off>\n");
        }

        return;
    }

    if (arg && kstrnicmp(arg, "sandbox", 7) == 0 && (arg[7] == ' ' || arg[7] == '\t')) {
        const char *p = arg + 8;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (kstricmp(p, "on") == 0 || kstricmp(p, "1") == 0) {
            s_tx_enabled = 1;
            desktop_tx_changed();
            kprintf("privacy: transactional sandboxes (tx) ON\n");
        } else if (kstricmp(p, "off") == 0 || kstricmp(p, "0") == 0) {
            s_tx_enabled = 0;
            desktop_tx_changed();
            kprintf("privacy: transactional sandboxes (tx) OFF\n");
        } else {
            kprintf("usage: privacy sandbox <on|off>\n");
        }

        return;
    }

    if (arg && kstrnicmp(arg, "add", 3) == 0 && (arg[3] == ' ' || arg[3] == '\t')) {
        const char *p = arg + 4;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (!*p) {
            kprintf("usage: privacy add <path>\n");
            return;
        }

        if (privacy_add_prefix(p)) {
            kprintf("privacy: added protected prefix %s\n", s_priv_pfx[s_npriv_pfx - 1]);
        } else {
            kprintf("privacy: could not add prefix (invalid or table full)\n");
        }

        return;
    }

    if (arg && kstrnicmp(arg, "remove", 6) == 0 && (arg[6] == ' ' || arg[6] == '\t')) {
        const char *p = arg + 7;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (!*p) {
            kprintf("usage: privacy remove <path>\n");
            return;
        }

        if (privacy_remove_prefix(p)) {
            kprintf("privacy: removed protected prefix %s\n", p);
        } else {
            kprintf("privacy: prefix '%s' not found\n", p);
        }

        return;
    }

    if (arg && ((kstrnicmp(arg, "windows", 7) == 0 && (arg[7] == ' ' || arg[7] == '\t')) ||
                (kstrnicmp(arg, "w:", 2) == 0 && (arg[2] == ' ' || arg[2] == '\t')))) {
        const char *p = arg + (up(arg[1]) == ':' ? 3 : 8);
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (kstricmp(p, "on") == 0 || kstricmp(p, "1") == 0) {
            if (ntfs_init()) {
                kprintf("privacy: Windows NTFS drive (W:) mounted READ-ONLY (this session)\n");
            } else {
                kprintf("privacy: no NTFS (Windows) drive found\n");
            }
        } else if (kstricmp(p, "always") == 0) {
            if (ntfs_init()) {
                if (ntfs_save_consent_cfg(1)) {
                    kprintf(
                        "privacy: Windows NTFS drive (W:) mounted READ-ONLY and saved as Always\n");
                } else {
                    kprintf("privacy: Windows NTFS drive (W:) mounted READ-ONLY (this session; "
                            "failed to save ntfs.cfg)\n");
                }
            } else {
                kprintf("privacy: no NTFS (Windows) drive found\n");
            }
        } else if (kstricmp(p, "off") == 0 || kstricmp(p, "0") == 0) {
            int save_ok = ntfs_clear_consent_cfg();
            if (!save_ok) {
                kprintf("privacy: warning: failed to update C:\\PetraOS\\config\\ntfs.cfg\n");
            }

            if (ntfs_unmount()) {
                kprintf("privacy: Windows NTFS drive (W:) OFF (unmounted)%s\n",
                        save_ok ? "" : " -- warning: startup consent not saved");
            } else if (save_ok) {
                kprintf("privacy: Windows NTFS drive (W:) saved OFF for next restart (files still "
                        "open on W:)\n");
            } else {
                kprintf("privacy: Windows NTFS drive (W:) still mounted (files open) and failed to "
                        "update ntfs.cfg\n");
            }
        } else {
            kprintf("usage: privacy windows <on|always|off>\n");
        }

        return;
    }

    if (arg && kstricmp(arg, "reload") == 0) {
        privacy_reload_cfg();
        kprintf("privacy: reloaded C:\\PetraOS\\config\\privacy.cfg\n");
        return;
    }

    kprintf("Privacy-tagged paths (processes reading these lose external network):\n");
    kprintf("  [volume]   W: NTFS drive (%s, startup=%s)\n",
            ntfs_mounted() ? "MOUNTED READ-ONLY" : "OFF", s_mount_windows ? "ALWAYS" : "OFF");
    kprintf("  [built-in] W:\\*          (%s)\n", s_priv_nvme ? "ON" : "OFF");
    kprintf("  [built-in] C:\\private    (%s)\n", s_priv_private ? "ON" : "OFF");
    kprintf("  [sandbox]  tx sandboxes  (%s)\n", s_tx_enabled ? "ON" : "OFF");
    for (int i = 0; i < s_npriv_pfx; i++) {
        kprintf("  [custom]   %s\n", s_priv_pfx[i]);
    }
    int n_tainted = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i] && g_procs[i]->net_blocked) {
            if (!n_tainted) {
                kprintf("Tainted processes:\n");
            }

            kprintf("  pid %-4u %-20s reason: %s\n", g_procs[i]->pid, g_procs[i]->name,
                    g_procs[i]->privacy_reason);
            n_tainted++;
        }
    }

    if (!n_tainted) {
        kprintf("Tainted processes: none\n");
    }
}

int vfs_is_ramdisk_img(const BootFile *f)
{
    if (!f) {
        return 0;
    }

    if (f >= g_boot.files && f < g_boot.files + g_boot.nfiles) {
        return 1;
    }

    if (f >= g_boot.sub && f < g_boot.sub + g_boot.nsub) {
        return 1;
    }

    return 0;
}

/* 1 if the NUL-terminated `name` equals the `len` characters at `seg`, without regard to case. */
static int seg_is(const char *name, const char *seg, usize len)
{
    for (usize i = 0; i < len; i++) {
        if (!name[i] || up(name[i]) != up(seg[i])) {
            return 0;
        }
    }
    return !name[len];
}

/* Look up a path relative to C:\PetraOS\system inside the boot ramdisk.
   Returns RAM_DIR with *dir set (0 = system root, else index in g_boot.dirs[] + 1),
   RAM_FILE with *file set, or RAM_NONE. */
enum { RAM_NONE, RAM_DIR, RAM_FILE };

static int ram_walk_rel(const char *rel, u32 *dir, const BootFile **file)
{
    const char *p = rel;
    u32 d = 0;
    while (*p) {
        usize len = 0;
        u32 i;
        while (p[len] && p[len] != '\\') {
            len++;
        }
        for (i = 0; i < g_boot.ndirs; i++) {
            if (g_boot.dirs[i].parent == d && seg_is(g_boot.dirs[i].name, p, len)) {
                break;
            }
        }

        if (i < g_boot.ndirs) {
            d = i + 1;
            p += len + (p[len] != 0);
            continue;
        }

        if (p[len]) {
            return RAM_NONE; /* a folder is missing */
        }

        if (!d) {
            for (i = 0; i < g_boot.nfiles; i++) {
                if (seg_is(g_boot.files[i].name, p, len)) {
                    *file = &g_boot.files[i];
                    return RAM_FILE;
                }
            }
        } else {
            for (i = 0; i < g_boot.nsub; i++) {
                if (g_boot.sub_dir[i] == d && seg_is(g_boot.sub[i].name, p, len)) {
                    *file = &g_boot.sub[i];
                    return RAM_FILE;
                }
            }
        }

        return RAM_NONE;
    }
    *dir = d;
    return RAM_DIR;
}

/* The ramdisk BootFile for a C:\PetraOS\system\... path, or NULL. */
static const BootFile *ram_at(const char *full)
{
    const char *rel = sys_ram_rel(full);
    if (!rel) {
        return NULL;
    }

    const BootFile *f = NULL;
    u32 d;
    return ram_walk_rel(rel, &d, &f) == RAM_FILE ? f : NULL;
}

/* Virtual read-only alias so C:\Windows\{System32,Sysnative,SysWOW64}\cmd.exe
   resolve to C:\PetraOS\system\cmd.exe for stat, open, and directory lookup. */
static int is_win_sys_dir(const char *full)
{
    if (!full || up(full[0]) != 'C' || full[1] != ':' || full[2] != '\\') {
        return 0;
    }

    return !kstricmp(full + 3, "Windows\\System32") || !kstricmp(full + 3, "Windows\\Sysnative") ||
           !kstricmp(full + 3, "Windows\\SysWOW64");
}

static int is_win_cmd_alias(const char *full)
{
    if (!full || up(full[0]) != 'C' || full[1] != ':' || full[2] != '\\') {
        return 0;
    }

    return !kstricmp(full + 3, "Windows\\System32\\cmd.exe") ||
           !kstricmp(full + 3, "Windows\\Sysnative\\cmd.exe") ||
           !kstricmp(full + 3, "Windows\\SysWOW64\\cmd.exe");
}

static int stat_win_cmd(FsStat *st)
{
    const BootFile *f = NULL;

    u32 d = 0;
    if (ram_walk_rel("cmd.exe", &d, &f) == RAM_FILE) {
        memset(st, 0, sizeof *st);
        st->size = f->size;
        st->attr = FS_ATTR_READONLY;
        kstrlcpy(st->name, f->name, sizeof st->name);
        return FS_OK;
    }

    if (fs_mounted()) {
        int e = fs_stat("\\PetraOS\\system\\cmd.exe", st);
        if (e == FS_OK) {
            st->attr |= FS_ATTR_READONLY;
            kstrlcpy(st->name, "cmd.exe", sizeof st->name);
            return FS_OK;
        }
    }

    return FS_ENOENT;
}

int stat_full(const char *full, FsStat *st)
{
    memset(st, 0, sizeof *st);

    if (!full[3]) { /* a root directory */
        if (full[0] == 'W' && !ntfs_mounted()) {
            return FS_ENODEV;
        }

        if (is_exro_drive(full[0]) && !exfat_ro_is_mounted(full[0])) {
            return FS_ENODEV;
        }

        st->attr =
            FS_ATTR_DIR |
            ((full[0] == 'W' || is_exro_drive(full[0]) || !fs_mounted()) ? FS_ATTR_READONLY : 0);
        return FS_OK;
    }

    if (full[0] == 'W') {
        return ntfs_stat(full + 2, st);
    }

    if (is_exro_drive(full[0])) {
        return exfat_ro_stat(full[0], full + 2, st);
    }

    if (g_proc != NULL && g_proc->tx_id != 0) {
        int tx_err = FS_OK;
        if (tx_intercept_stat(g_proc->tx_id, full, st, &tx_err)) {
            return tx_err;
        }
    }

    const char *rel = sys_ram_rel(full);
    if (rel && rel[0]) {
        const BootFile *f = NULL;

        u32 d = 0;
        if (ram_walk_rel(rel, &d, &f) == RAM_FILE) {
            st->size = f->size;
            st->attr = FS_ATTR_READONLY;
            kstrlcpy(st->name, f->name, sizeof st->name);
            return FS_OK;
        }
    }

    if (fs_mounted()) {
        int e = fs_stat(full + 2, st);
        if (e != FS_ENOENT) {
            return e;
        }
    }

    if (!kstricmp(full, "C:\\PetraOS")) {
        st->attr = FS_ATTR_DIR | (!fs_mounted() ? FS_ATTR_READONLY : 0);
        kstrlcpy(st->name, "PetraOS", sizeof st->name);
        return FS_OK;
    }

    if (rel) {
        const BootFile *f = NULL;
        u32 d = 0;

        int kind = ram_walk_rel(rel, &d, &f);
        if (kind == RAM_NONE) {
            return FS_ENOENT;
        }

        st->size = kind == RAM_FILE ? f->size : 0;
        st->attr = (kind == RAM_DIR ? FS_ATTR_DIR : 0) | FS_ATTR_READONLY;
        kstrlcpy(st->name, kind == RAM_FILE ? f->name : (d ? g_boot.dirs[d - 1].name : "system"),
                 sizeof st->name);
        return FS_OK;
    }

    if (is_win_cmd_alias(full) && stat_win_cmd(st) == FS_OK) {
        return FS_OK;
    }

    return fs_mounted() ? FS_ENOENT : FS_ENODEV;
}

/* flags: FS_O_*. want_write: the caller will write through the handle. */
int open_full(const char *full, u32 flags, int want_write, VFile *v)
{
    v->ram = NULL;
    v->d = NULL;
    v->ntfs = NULL;
    v->exro = NULL;

    if (!full[3]) {
        return FS_EISDIR;
    }

    if (g_proc != NULL && privacy_is_path(full)) {
        privacy_mark_proc(g_proc, full);
    }

    if (full[0] == 'W') {
        if (!ntfs_mounted()) {
            return FS_ENODEV;
        }

        if (want_write || (flags & (FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC))) {
            return VFS_EROFS; /* W: is strictly read-only! */
        }

        return ntfs_open(full + 2, &v->ntfs);
    }

    if (is_exro_drive(full[0])) {
        if (!exfat_ro_is_mounted(full[0])) {
            return FS_ENODEV;
        }

        if (want_write || (flags & (FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC))) {
            return VFS_EROFS; /* external exFAT drives are strictly read-only */
        }

        return exfat_ro_open(full[0], full + 2, &v->exro);
    }

    if (g_proc != NULL && is_sys_read_protected(full)) {
        return VFS_EROFS;
    }

    if (want_write || (flags & (FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC))) {
        if (g_proc != NULL && (is_sys_protected(full) || is_petraos_root(full))) {
            return VFS_EROFS;
        }

        if (g_proc != NULL && g_proc->tx_id != 0) {
            int tx_err = FS_OK;
            if (tx_intercept_open(g_proc->tx_id, full, flags, want_write, v, &tx_err)) {
                return tx_err;
            }
        }

        if (!fs_mounted()) {
            return VFS_EROFS;
        }

        return fs_open(full + 2, flags | FS_O_WRITE, &v->d);
    }

    if (g_proc != NULL && g_proc->tx_id != 0) {
        int tx_err = FS_OK;
        if (tx_intercept_open(g_proc->tx_id, full, flags, 0, v, &tx_err)) {
            return tx_err;
        }
    }

    const char *rel = sys_ram_rel(full);
    if (rel && rel[0]) {
        u32 d = 0;
        if (ram_walk_rel(rel, &d, &v->ram) == RAM_FILE) {
            return FS_OK;
        }

        v->ram = NULL;
    }

    if (fs_mounted()) {
        int e = fs_open(full + 2, flags, &v->d);
        if (e != FS_ENOENT) {
            return e;
        }
    }

    if (rel) {
        u32 d = 0;

        int kind = ram_walk_rel(rel, &d, &v->ram);
        if (kind == RAM_DIR) {
            return FS_EISDIR;
        }

        if (kind == RAM_FILE) {
            return FS_OK;
        }

        return FS_ENOENT;
    }

    if (!kstricmp(full, "C:\\PetraOS")) {
        return FS_EISDIR;
    }

    if (is_win_cmd_alias(full)) {
        u32 d = 0;
        if (ram_walk_rel("cmd.exe", &d, &v->ram) == RAM_FILE) {
            return FS_OK;
        }

        v->ram = NULL;

        if (fs_mounted()) {
            return fs_open("\\PetraOS\\system\\cmd.exe", flags, &v->d);
        }
    }

    return fs_mounted() ? FS_ENOENT : FS_ENODEV;
}

/* Read into / write from a KERNEL buffer. Bytes transferred, or < 0. */
i64 vread(const VFile *v, u64 off, void *buf, u64 n)
{
    if (v->ntfs) {
        return ntfs_read(v->ntfs, off, buf, n);
    }

    if (v->exro) {
        return exfat_ro_read(v->exro, off, buf, n);
    }

    if (!v->ram) {
        return fs_read(v->d, off, buf, n);
    }

    u64 c = off < v->ram->size ? v->ram->size - off : 0;
    if (c > n) {
        c = n;
    }

    memcpy(buf, v->ram->data + off, c);
    return (i64)c;
}

int readdir_full(const char *full, u64 *cookie, FsStat *st)
{
    if (g_proc != NULL && privacy_is_path(full)) {
        privacy_mark_proc(g_proc, full);
    }

    if (full[0] == 'W') {
        return ntfs_readdir(full + 2, cookie, st);
    }

    if (is_exro_drive(full[0])) {
        return exfat_ro_readdir(full[0], full + 2, cookie, st);
    }

    /* Phase 0: real exFAT entries on C: */
    if (!(*cookie & (RAM_COOKIE_BIT | VIRT_COOKIE_BIT | TX_COOKIE_BIT))) {
        if (fs_mounted()) {
            for (;;) {
                int r = fs_readdir(full + 2, cookie, st);
                if (r > 0) {
                    if (g_proc && g_proc->tx_id &&
                        tx_readdir_hidden(g_proc->tx_id, full, st->name)) {
                        continue;
                    }

                    /* A boot ramdisk file takes precedence over a disk file of the
                       same name (stat_full, open_full): list what opening it gives. */
                    char child[VFS_PATH];

                    const BootFile *rf =
                        sys_ram_rel(full) && join(full, st->name, child) ? ram_at(child) : NULL;
                    if (rf) {
                        st->size = rf->size;
                        st->attr = FS_ATTR_READONLY;
                    }

                    return 1;
                }

                if (r < 0 && r != FS_ENOENT) {
                    return r;
                }

                break;
            }
        }

        if (g_proc && g_proc->tx_id && full[0] == 'C') {
            u64 ti = 0;
            if (tx_readdir_next(g_proc->tx_id, full, &ti, st)) {
                *cookie = TX_COOKIE_BIT | ti;
                return 1;
            }
        }

        /* Transition to virtual PetraOS / system / ramdisk fallback entries */
        if (!full[3]) {
            FsStat tmp;

            if (!fs_mounted() || fs_stat("\\PetraOS", &tmp) != FS_OK) {
                memset(st, 0, sizeof *st);
                st->attr = FS_ATTR_DIR | (!fs_mounted() ? FS_ATTR_READONLY : 0);
                kstrlcpy(st->name, "PetraOS", sizeof st->name);
                *cookie = VIRT_COOKIE_BIT;
                return 1;
            }

            return 0;
        }

        if (!kstricmp(full, "C:\\PetraOS")) {
            FsStat tmp;

            if (!fs_mounted() || fs_stat("\\PetraOS\\system", &tmp) != FS_OK) {
                memset(st, 0, sizeof *st);
                st->attr = FS_ATTR_DIR | FS_ATTR_READONLY;
                kstrlcpy(st->name, "system", sizeof st->name);
                *cookie = VIRT_COOKIE_BIT;
                return 1;
            }

            return 0;
        }

        if (is_win_sys_dir(full)) {
            char child[VFS_PATH];
            FsStat tmp;

            if ((!fs_mounted() || !join(full, "cmd.exe", child) ||
                 fs_stat(child + 2, &tmp) != FS_OK) &&
                stat_win_cmd(st) == FS_OK) {
                *cookie = VIRT_COOKIE_BIT;
                return 1;
            }

            return 0;
        }

        if (sys_ram_rel(full) != NULL) {
            *cookie = RAM_COOKIE_BIT;
        } else {
            return fs_mounted() ? 0 : FS_ENOENT;
        }
    }

    if (*cookie & TX_COOKIE_BIT) {
        if (g_proc && g_proc->tx_id && full[0] == 'C') {
            u64 ti = *cookie & ~TX_COOKIE_BIT;
            if (tx_readdir_next(g_proc->tx_id, full, &ti, st)) {
                *cookie = TX_COOKIE_BIT | ti;
                return 1;
            }
        }

        return 0;
    }

    if (*cookie & VIRT_COOKIE_BIT) {
        return 0;
    }

    /* Phase 1: ramdisk entries under C:\PetraOS\system\, deduplicated against disk */
    const char *rel = sys_ram_rel(full);
    if (!rel) {
        return 0;
    }

    const BootFile *f = NULL;

    u32 d = 0;
    if (ram_walk_rel(rel, &d, &f) != RAM_DIR) {
        return f ? FS_ENOTDIR : FS_ENOENT;
    }

    memset(st, 0, sizeof *st);
    for (u64 c = *cookie & ~RAM_COOKIE_BIT;; c++) {
        const char *ename = NULL;
        u64 esize = 0;
        u32 eattr = FS_ATTR_READONLY;

        if (c < g_boot.ndirs) {
            if (g_boot.dirs[c].parent != d) {
                continue;
            }

            ename = g_boot.dirs[c].name;
            eattr |= FS_ATTR_DIR;
        } else {
            u64 i = c - g_boot.ndirs;
            if (i >= (d ? g_boot.nsub : g_boot.nfiles)) {
                return 0;
            }

            if (d && g_boot.sub_dir[i] != d) {
                continue;
            }

            f = d ? &g_boot.sub[i] : &g_boot.files[i];
            ename = f->name;
            esize = f->size;
        }

        if (fs_mounted()) {
            char child[VFS_PATH];
            FsStat tmp;

            if (join(full, ename, child) && fs_stat(child + 2, &tmp) == FS_OK) {
                continue; /* disk entry already returned in Phase 0 */
            }
        }

        st->size = esize;
        st->attr = eattr;
        kstrlcpy(st->name, ename, sizeof st->name);
        *cookie = RAM_COOKIE_BIT | (c + 1);
        return 1;
    }
}

int vfs_stat(const char *path, FsStat *st)
{
    char full[VFS_PATH];
    return vfs_full(path, full) ? stat_full(full, st) : FS_EINVAL;
}

int vfs_readdir(const char *dir, u64 *cookie, FsStat *st)
{
    char full[VFS_PATH];
    return vfs_full(dir, full) ? readdir_full(full, cookie, st) : FS_EINVAL;
}

i64 vfs_read_file(const char *path, void *buf, usize cap)
{
    char full[VFS_PATH];
    VFile v;

    if (!vfs_full(path, full)) {
        return FS_EINVAL;
    }

    int e = open_full(full, 0, 0, &v);
    if (e != FS_OK) {
        return e;
    }

    u64 sz = vsize(&v);
    u64 want = sz < (u64)cap ? sz : (u64)cap;

    i64 got = want ? vread(&v, 0, buf, want) : 0;
    if (got > 0 && v.d) {
        u64 fkey = fs_key(v.d);
        if (fkey) {
            file32_fshm_sync_read(fkey, 0, buf, (u64)got);
        }
    }

    vclose(&v);
    return got;
}

int vfs_write_file(const char *path, const void *buf, usize len)
{
    char full[VFS_PATH];
    VFile v;

    if (!vfs_full(path, full)) {
        return FS_EINVAL;
    }

    int e = open_full(full, FS_O_WRITE | FS_O_CREATE, 1, &v);
    if (e != FS_OK) {
        return e;
    }

    if (!v.d) {
        vclose(&v);
        return VFS_EROFS;
    }

    u64 fkey = fs_key(v.d);
    if (fkey && file32_fshm_min_size(fkey) > (u64)len) {
        vclose(&v);
        return FS_EBUSY;
    }

    if (len > 0) {
        i64 w = fs_write(v.d, 0, buf, (u64)len);
        if (w < 0) {
            vclose(&v);
            return (int)w;
        }

        if ((usize)w != len) {
            vclose(&v);
            return FS_EIO;
        }

        if (fkey) {
            file32_fshm_sync_write(fkey, 0, buf, (u64)len);
        }
    }

    e = fs_truncate_checked(v.d, (u64)len, file32_fshm_min_size);
    vclose(&v);

    if (e == FS_OK) {
        file32_dir_watch_notify_ex(full, FILE_ACTION_MODIFIED, 0);
    }

    return e;
}

int vfs_stream_read(const char *path, int (*cb)(void *ctx, const void *buf, u64 n), void *ctx,
                    u64 *out_size)
{
    char full[VFS_PATH];
    VFile v;

    if (out_size) {
        *out_size = 0;
    }

    if (!cb || !vfs_full(path, full)) {
        return FS_EINVAL;
    }

    int e = open_full(full, 0, 0, &v);
    if (e != FS_OK) {
        return e;
    }

    u64 pages = 8;

    void *kb = io_buf(&pages);
    if (!kb) {
        vclose(&v);
        return FS_ENOMEM;
    }

    u64 off = 0;
    i64 r = 0;
    while ((r = vread(&v, off, kb, pages * PAGE_SIZE)) > 0) {
        if (cb(ctx, kb, (u64)r) < 0) {
            e = FS_EIO;
            break;
        }

        off += (u64)r;
    }

    if (e == FS_OK && r < 0) {
        e = (int)r;
    }

    pages_free(kb, pages);
    vclose(&v);

    if (out_size) {
        *out_size = off;
    }

    return e;
}

int vfs_chdir(const char *path)
{
    char full[VFS_PATH];
    FsStat st;
    int e;

    if (!vfs_full(path, full)) {
        return FS_EINVAL;
    }

    if ((e = stat_full(full, &st)) != FS_OK) {
        return e;
    }

    if (!(st.attr & FS_ATTR_DIR)) {
        return FS_ENOTDIR;
    }

    kstrlcpy((char *)vfs_cwd(), full, VFS_PATH);
    return FS_OK;
}

int vfs_mkdir(const char *path)
{
    char full[VFS_PATH];
    FsStat st;

    if (!vfs_full(path, full)) {
        return FS_EINVAL;
    }

    if (!full[3]) {
        return FS_EEXIST;
    }

    if (g_proc != NULL && is_sys_protected(full)) {
        return stat_full(full, &st) == FS_OK ? FS_EEXIST : VFS_EROFS;
    }

    if (g_proc != NULL && g_proc->tx_id != 0) {
        int tx_err = FS_OK;
        if (tx_intercept_mkdir(g_proc->tx_id, full, &tx_err)) {
            return tx_err;
        }
    }

    if (full[0] == 'W' || is_exro_drive(full[0]) || !fs_mounted()) {
        return stat_full(full, &st) == FS_OK ? FS_EEXIST : VFS_EROFS;
    }

    const char *rel = sys_ram_rel(full);
    if (rel && rel[0]) {
        const BootFile *rf = NULL;

        u32 d = 0;
        if (ram_walk_rel(rel, &d, &rf) == RAM_DIR) {
            return FS_EEXIST;
        }
    }

    return fs_mkdir(full + 2);
}

int vfs_remove(const char *path, int dir)
{
    char full[VFS_PATH];
    FsStat st;
    int e;

    if (!vfs_full(path, full)) {
        return FS_EINVAL;
    }

    if (g_proc != NULL && (is_sys_protected(full) || is_petraos_root(full))) {
        return VFS_EROFS;
    }

    if (g_proc != NULL && privacy_is_path(full)) {
        privacy_mark_proc(g_proc, full);
    }

    if (g_proc != NULL && g_proc->tx_id != 0) {
        int tx_err = FS_OK;
        if (tx_intercept_remove(g_proc->tx_id, full, dir, &tx_err)) {
            return tx_err;
        }
    }

    if ((e = stat_full(full, &st)) != FS_OK) {
        return e;
    }

    if (!!(st.attr & FS_ATTR_DIR) != !!dir) {
        return dir ? FS_ENOTDIR : FS_EISDIR;
    }

    if (full[0] == 'W' || is_exro_drive(full[0]) || !full[3] || !fs_mounted()) {
        return VFS_EROFS;
    }

    if (fs_stat(full + 2, &st) != FS_OK) {
        return VFS_EROFS;
    }

    return fs_remove(full + 2);
}

/* 1 if `dir` is a strict ancestor of any privacy-protected prefix (so renaming `dir`
   would move a protected folder out from under its configured prefix). */
static int privacy_contains_protected(const char *dir)
{
    if (!dir || !dir[0]) {
        return 0;
    }

    if (s_priv_private && path_prefix_match("C:\\private", dir) &&
        !vfs_same_path("C:\\private", dir)) {
        return 1;
    }

    for (int i = 0; i < s_npriv_pfx; i++) {
        if (path_prefix_match(s_priv_pfx[i], dir) && !vfs_same_path(s_priv_pfx[i], dir)) {
            return 1;
        }
    }
    return 0;
}

int vfs_rename(const char *from, const char *to)
{
    char a[VFS_PATH], b[VFS_PATH];

    if (!vfs_full(from, a) || !vfs_full(to, b)) {
        return FS_EINVAL;
    }

    if (a[0] != b[0]) {
        return FS_EINVAL; /* not across volumes */
    }

    if (g_proc != NULL &&
        (is_sys_protected(a) || is_sys_protected(b) || is_petraos_root(a) || is_petraos_root(b))) {
        return VFS_EROFS;
    }

    if (g_proc != NULL && privacy_contains_protected(a)) {
        return VFS_EROFS;
    }

    if (g_proc != NULL && (privacy_is_path(a) || privacy_is_path(b))) {
        privacy_mark_proc(g_proc, privacy_is_path(a) ? a : b);

        /* H3: refuse moving a privacy-tagged directory or file out of a private prefix. */
        if (privacy_is_path(a) && !privacy_is_path(b)) {
            return VFS_EROFS;
        }
    }

    if (g_proc != NULL && g_proc->tx_id != 0) {
        int tx_err = FS_OK;
        if (tx_intercept_rename(g_proc->tx_id, a, b, &tx_err)) {
            return tx_err;
        }
    }

    if (a[0] == 'W' || is_exro_drive(a[0]) || !fs_mounted()) {
        return VFS_EROFS;
    }

    if (!a[3] || !b[3]) {
        return FS_EINVAL;
    }

    FsStat st;

    if (fs_stat(a + 2, &st) != FS_OK) {
        return stat_full(a, &st) == FS_OK ? VFS_EROFS : FS_ENOENT;
    }

    return fs_rename(a + 2, b + 2);
}

static u32 s_vfs_tmp_seq;

/* Case-insensitive path comparison using exFAT's Latin-1 upcase rule (fs_upcase_u16). */
int vfs_same_path(const char *a, const char *b)
{
    while (*a && *b) {
        if (fs_upcase_u16((u8)*a) != fs_upcase_u16((u8)*b)) {
            return 0;
        }

        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* Pick a non-existent temporary path on C: in the same directory as `target` (or C:\ fallback). */
static int vfs_temp_path(const char *target, char *out)
{
    char dir[VFS_PATH], name[32];
    FsStat st;
    split(target, dir);
    for (int tries = 0; tries < 64; tries++) {
        u32 seq = ++s_vfs_tmp_seq;
        if (!seq) {
            seq = ++s_vfs_tmp_seq;
        }

        ksnprintf(name, sizeof name, ".ptmp%04x", seq & 0xFFFFu);

        if ((join(dir, name, out) || join("C:\\", name, out)) && stat_full(out, &st) == FS_ENOENT) {
            return 1;
        }
    }
    return 0;
}

/* Safely replace `dst` with `src` (both normalized C: paths), optionally saving `dst`
   to `bak`. Validates `src` before touching `dst`, and restores `dst` (and any prior `bak`)
   if the final rename fails. */
int vfs_replace(const char *dst, const char *src, const char *bak)
{
    FsStat st;
    char tmp[VFS_PATH];

    if (dst[0] != 'C' || src[0] != 'C' || (bak && bak[0] != 'C')) {
        return VFS_EROFS;
    }

    if (g_proc != NULL &&
        (is_sys_protected(dst) || is_sys_protected(src) || is_petraos_root(dst) ||
         is_petraos_root(src) || (bak && (is_sys_protected(bak) || is_petraos_root(bak))))) {
        return VFS_EROFS;
    }

    if (vfs_same_path(src, dst)) {
        return FS_EBUSY;
    }

    if (bak && (vfs_same_path(bak, dst) || vfs_same_path(bak, src))) {
        return FS_EBUSY;
    }

    int e = stat_full(src, &st);
    if (e != FS_OK) {
        return e;
    }

    if (st.attr & FS_ATTR_DIR) {
        return FS_EISDIR;
    }

    int de = stat_full(dst, &st);
    if (de != FS_OK && de != FS_ENOENT) {
        return de;
    }

    if (de == FS_OK && (st.attr & FS_ATTR_DIR)) {
        return FS_EISDIR;
    }

    if (de == FS_ENOENT) {
        return vfs_rename(src, dst);
    }

    if (bak) {
        int had_bak = 0;

        int be = stat_full(bak, &st);
        if (be == FS_OK) {
            if (st.attr & FS_ATTR_DIR) {
                return FS_EISDIR;
            }

            if (!vfs_temp_path(bak, tmp)) {
                return FS_ENOSPC;
            }

            if ((be = vfs_rename(bak, tmp)) != FS_OK) {
                return be;
            }

            had_bak = 1;
        } else if (be != FS_ENOENT) {
            return be;
        }

        if ((be = vfs_rename(dst, bak)) != FS_OK) {
            if (had_bak) {
                vfs_rename(tmp, bak);
            }

            return be;
        }

        if ((e = vfs_rename(src, dst)) == FS_OK) {
            if (had_bak) {
                vfs_remove(tmp, 0);
            }

            return FS_OK;
        }

        vfs_rename(bak, dst);

        if (had_bak) {
            vfs_rename(tmp, bak);
        }

        return e;
    }

    if (!vfs_temp_path(dst, tmp)) {
        return FS_ENOSPC;
    }

    int be = vfs_rename(dst, tmp);
    if (be != FS_OK) {
        return be;
    }

    if ((e = vfs_rename(src, dst)) == FS_OK) {
        vfs_remove(tmp, 0);
        return FS_OK;
    }

    vfs_rename(tmp, dst);
    return e;
}

int vfs_copy(const char *from, const char *to, int excl, u64 *bytes)
{
    char a[VFS_PATH], b[VFS_PATH], tmp[VFS_PATH], bak[VFS_PATH];
    VFile s, d;
    FsStat dst_st;
    u64 pages = IO_PAGES, off = 0;
    i64 r = 0;
    int e, dst_exists = 0;
    const char *write_path;

    if (bytes) {
        *bytes = 0;
    }

    if (!vfs_full(from, a) || !vfs_full(to, b)) {
        return FS_EINVAL;
    }

    if (g_proc != NULL && (is_sys_protected(b) || is_petraos_root(b))) {
        return VFS_EROFS;
    }

    if (vfs_same_path(a, b)) {
        return FS_EBUSY; /* onto itself (incl. Latin-1 case variants) */
    }

    if (g_proc != NULL && g_proc->tx_id != 0 && b[0] == 'C') {
        return tx_intercept_copy(g_proc->tx_id, a, b, excl, bytes);
    }

    if ((e = open_full(a, 0, 0, &s)) != FS_OK) {
        return e;
    }

    if (b[0] != 'C' || !b[3]) {
        e = open_full(b, FS_O_CREATE | (excl ? FS_O_EXCL : FS_O_TRUNC), 1, &d);
        vclose(&s);
        return e;
    }

    e = stat_full(b, &dst_st);
    if (e == FS_OK) {
        if (dst_st.attr & FS_ATTR_DIR) {
            vclose(&s);
            return FS_EISDIR;
        }

        if (excl) {
            vclose(&s);
            return FS_EEXIST;
        }

        dst_exists = 1;
    } else if (e != FS_ENOENT) {
        vclose(&s);
        return e;
    }

    if (dst_exists) {
        VFile probe;

        if (open_full(b, 0, 0, &probe) == FS_OK) {
            u64 fkey = probe.d ? fs_key(probe.d) : 0;
            vclose(&probe);

            if (fkey && file32_fshm_min_size(fkey) > 0) {
                vclose(&s);
                return VFS_EMAPPED;
            }
        }

        if (!vfs_temp_path(b, tmp)) {
            vclose(&s);
            return FS_ENOSPC;
        }

        write_path = tmp;
    } else {
        write_path = b;
    }

    e = open_full(write_path, FS_O_CREATE | FS_O_EXCL, 1, &d);

    void *kb = e == FS_OK ? io_buf(&pages) : NULL;
    if (e == FS_OK && !kb) {
        e = FS_ENOMEM;
    }

    while (e == FS_OK && (r = vread(&s, off, kb, pages * PAGE_SIZE)) > 0) {
        i64 w = fs_write(d.d, off, kb, (u64)r);
        if (w != r) {
            e = w < 0 ? (int)w : FS_ENOSPC;
        }

        off += (u64)r;
    }

    if (e == FS_OK && r < 0) {
        e = (int)r;
    }

    if (kb) {
        pages_free(kb, pages);
    }

    if (d.d) {
        vclose(&d);

        if (e != FS_OK) {
            fs_remove(write_path + 2);
        }
    }

    if (e != FS_OK || !dst_exists) {
        vclose(&s);

        if (bytes && e == FS_OK) {
            *bytes = off;
        }

        return e;
    }

    /* Re-check destination file mapping before replacing in case mapped mid-copy. */
    {
        VFile probe;

        if (open_full(b, 0, 0, &probe) == FS_OK) {
            u64 fkey = probe.d ? fs_key(probe.d) : 0;
            vclose(&probe);

            if (fkey && file32_fshm_min_size(fkey) > 0) {
                vclose(&s);
                fs_remove(tmp + 2);
                return VFS_EMAPPED;
            }
        }
    }
    /* Replace existing destination via temp backup while `s` is still open
       (also catches any custom volume upcase collision as FS_EBUSY). */
    int moved_bak = 0;

    if (!vfs_temp_path(b, bak)) {
        vclose(&s);
        fs_remove(tmp + 2);
        return FS_ENOSPC;
    }

    e = fs_rename(b + 2, bak + 2);
    if (e == FS_OK) {
        moved_bak = 1;
    } else if (e != FS_ENOENT) {
        vclose(&s);
        fs_remove(tmp + 2);
        return e;
    }

    vclose(&s);

    e = fs_rename(tmp + 2, b + 2);
    if (e == FS_OK) {
        if (moved_bak) {
            fs_remove(bak + 2);
        }
    } else {
        if (moved_bak) {
            fs_rename(bak + 2, b + 2);
        }

        fs_remove(tmp + 2);
    }

    if (bytes && e == FS_OK) {
        *bytes = off;
    }

    return e;
}

int vfs_usage(const char *path, u64 *total, u64 *free_bytes)
{
    char full[VFS_PATH];

    if (!vfs_full(path, full)) {
        return FS_EINVAL;
    }

    *total = *free_bytes = 0;

    if (full[0] == 'C') {
        if (fs_mounted()) {
            fs_usage(total, free_bytes);
        } else {
            for (u32 i = 0; i < g_boot.nfiles; i++) {
                *total += g_boot.files[i].size;
            }
            for (u32 i = 0; i < g_boot.nsub; i++) {
                *total += g_boot.sub[i].size;
            }
        }
    } else if (full[0] == 'W') {
        if (!ntfs_mounted()) {
            return FS_ENODEV;
        }

        ntfs_usage(total, free_bytes);
    } else if (is_exro_drive(full[0])) {
        if (!exfat_ro_is_mounted(full[0])) {
            return FS_ENODEV;
        }

        exfat_ro_usage(full[0], total, free_bytes);
    } else {
        return FS_ENODEV;
    }

    return FS_OK;
}

static const BootFile *img_at(const char *full);

static const char *proc_env_path(void)
{
    if (!g_proc || !g_proc->w.env) {
        return NULL;
    }

    const char *env = g_proc->w.env;
    usize off = 0;
    while (off < PAGE_SIZE && env[off]) {
        usize len = 0;
        while (off + len < PAGE_SIZE && env[off + len]) {
            len++;
        }

        if (len > 5 && env[off + 4] == '=' && !kstrnicmp(env + off, "PATH=", 5)) {
            return env + off + 5;
        }

        off += len + 1;
    }
    return NULL;
}

static int try_search_dir(const char *dir, const char *name, const char *alt, char *out,
                          const BootFile **img_out)
{
    if (!dir || !dir[0]) {
        return 0;
    }

    if (join(dir, name, out)) {
        if (img_out) {
            const BootFile *f = img_at(out);
            if (f) {
                *img_out = f;
                return 1;
            }
        } else if (is_file(out)) {
            return 1;
        }
    }

    if (alt && join(dir, alt, out)) {
        if (img_out) {
            const BootFile *f = img_at(out);
            if (f) {
                *img_out = f;
                return 1;
            }
        } else if (is_file(out)) {
            return 1;
        }
    }

    return 0;
}

static int is_sys64_dir(const char *dir)
{
    char norm[VFS_PATH];

    if (!dir || !dir[0] || !vfs_full(dir, norm)) {
        return 0;
    }

    return !kstricmp(norm, "C:\\PetraOS\\system") || !kstricmp(norm, "C:\\Windows\\System32");
}

/* Standard search order for programs and DLLs:
   exe dir, AddDllDirectory list, SetDllDirectory, cwd, System32, X:\, and PATH env dirs.
   When SetDefaultDllDirectories was called and is_dll != 0, restrict DLL search to the
   selected flags (application dir, AddDllDirectory user dirs, and/or System32/SysWOW64),
   excluding CWD, SetDllDirectory, and PATH.
   For WoW64 DLL loads (img_out != NULL), SysWOW64 takes precedence over the 64-bit
   system directories (even when the 32-bit EXE itself lives in C:\PetraOS\system). */
static int vfs_search_dirs(const char *name, const char *alt, char *out, const BootFile **img_out,
                           int is_dll)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    int wow64_dll = (g_proc && g_proc->is_wow64 && img_out != NULL);

    if (is_dll && s && s->default_dll_dirs != 0) {
        u32 f = s->default_dll_dirs;
        if (f & (LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_APPLICATION_DIR)) {
            if (s->exedir[0] && !(wow64_dll && is_sys64_dir(s->exedir)) &&
                try_search_dir(s->exedir, name, alt, out, img_out)) {
                return 1;
            }
        }

        if (f & (LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_USER_DIRS)) {
            for (int i = 0; i < MAX_DLL_DIRS; i++) {
                if (s->add_dirs[i].used &&
                    try_search_dir(s->add_dirs[i].path, name, alt, out, img_out)) {
                    return 1;
                }
            }
        }

        if (f & (LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            if (g_proc && g_proc->is_wow64) {
                if (try_search_dir("C:\\PetraOS\\system\\SysWOW64", name, alt, out, img_out)) {
                    return 1;
                }

                if (try_search_dir("C:\\Windows\\SysWOW64", name, alt, out, img_out)) {
                    return 1;
                }
            }

            if (try_search_dir("C:\\PetraOS\\system", name, alt, out, img_out)) {
                return 1;
            }

            if (try_search_dir("C:\\Windows\\System32", name, alt, out, img_out)) {
                return 1;
            }
        }

        return 0;
    }

    if (s && s->exedir[0] && !(wow64_dll && is_sys64_dir(s->exedir)) &&
        try_search_dir(s->exedir, name, alt, out, img_out)) {
        return 1;
    }

    if (s) {
        for (int i = 0; i < MAX_DLL_DIRS; i++) {
            if (s->add_dirs[i].used &&
                try_search_dir(s->add_dirs[i].path, name, alt, out, img_out)) {
                return 1;
            }
        }

        if (s->dlldir[0] && try_search_dir(s->dlldir, name, alt, out, img_out)) {
            return 1;
        }
    }

    if (!(s && s->dlldir_nocwd && img_out != NULL)) {
        const char *cwd = vfs_cwd();
        if (!(wow64_dll && is_sys64_dir(cwd)) && try_search_dir(cwd, name, alt, out, img_out)) {
            return 1;
        }
    }

    if (g_proc && g_proc->is_wow64) {
        if (try_search_dir("C:\\PetraOS\\system\\SysWOW64", name, alt, out, img_out)) {
            return 1;
        }

        if (try_search_dir("C:\\Windows\\SysWOW64", name, alt, out, img_out)) {
            return 1;
        }
    }

    if (try_search_dir("C:\\PetraOS\\system", name, alt, out, img_out)) {
        return 1;
    }

    if (try_search_dir("C:\\Windows\\System32", name, alt, out, img_out)) {
        return 1;
    }

    const char *path = proc_env_path();
    if (path) {
        char seg[VFS_PATH], full_dir[VFS_PATH];
        const char *p = path;
        while (*p) {
            while (*p == ';' || *p == ' ') {
                p++;
            }

            if (!*p) {
                break;
            }

            const char *start = p;
            while (*p && *p != ';') {
                p++;
            }
            const char *end = p;
            while (end > start && end[-1] == ' ') {
                end--;
            }

            if (end - start >= 2 && start[0] == '"' && end[-1] == '"') {
                start++;
                end--;
            }

            usize len = (usize)(end - start);
            if (len > 0 && len < VFS_PATH) {
                memcpy(seg, start, len);
                seg[len] = 0;

                if (vfs_full(seg, full_dir) && try_search_dir(full_dir, name, alt, out, img_out)) {
                    return 1;
                }
            }
        }
    }

    return 0;
}

void vfs_set_default_dll_dirs(u32 flags)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    if (s) {
        s->default_dll_dirs = flags;
    }
}

int vfs_search_file(const char *name, char *out)
{
    for (const char *p = name; *p; p++) {
        if (is_sep(*p) || *p == ':') {
            return vfs_full(name, out) && is_file(out);
        }
    }
    return vfs_search_dirs(name, NULL, out, NULL, 1);
}

void vfs_add_dll_dir(const char *dir)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    char full[VFS_PATH];

    if (!s || !dir || !dir[0] || !vfs_full(dir, full)) {
        return;
    }

    for (int i = 0; i < MAX_DLL_DIRS; i++) {
        if (s->add_dirs[i].used && !kstricmp(s->add_dirs[i].path, full)) {
            return;
        }
    }
    for (int i = 0; i < MAX_DLL_DIRS; i++) {
        if (s->add_dirs[i].used) {
            continue;
        }

        u32 ck = ++s->next_dll_cookie;
        if (!ck) {
            ck = ++s->next_dll_cookie;
        }

        s->add_dirs[i].used = 1;
        s->add_dirs[i].cookie = ck;
        kstrlcpy(s->add_dirs[i].path, full, VFS_PATH);
        return;
    }
}

int vfs_find_program(const char *name, char *out)
{
    char exe[MAX_PATH];
    int has_path = 0;

    if (kstrlen(name) + 8 > MAX_PATH) {
        return 0;
    }

    for (const char *p = name; *p; p++) {
        if (is_sep(*p) || *p == ':') {
            has_path = 1;
            break;
        }
    }
    ksnprintf(exe, sizeof exe, "%s.exe", name);

    if (has_path) {
        if (vfs_full(name, out) && is_win_cmd_alias(out)) {
            if (vfs_full("C:\\PetraOS\\system\\cmd.exe", out) && is_file(out)) {
                return 1;
            }
        }

        if ((vfs_full(name, out) && is_file(out)) || (vfs_full(exe, out) && is_file(out))) {
            return 1;
        }

        /* Redirect hardcoded Windows cmd.exe paths (e.g. C:\Windows\System32\cmd.exe) to
         * X:\cmd.exe. */
        const char *base = name;
        for (const char *p = name; *p; p++) {
            if (is_sep(*p) || *p == ':') {
                base = p + 1;
            }
        }

        if (!kstricmp(base, "cmd.exe") || !kstricmp(base, "cmd")) {
            if (vfs_full("C:\\PetraOS\\system\\cmd.exe", out) && is_file(out)) {
                return 1;
            }
        }

        return 0;
    }

    return vfs_search_dirs(name, exe, out, NULL, 0);
}

/* ------------------------------------------------------ program images */
/* Per-thread image cache slots + per-process loader mutex (Process.loader_mtx):
   loading a large EXE on C:/W: never blocks other processes (or X: ramdisk apps)
   from launching concurrently, while threads of the same process still serialise
   LoadLibrary updates to g_mods / g_img_next. */
#define NIMG_ACTIVE 32
static Thread *s_img_active[NIMG_ACTIVE];
static struct {
    Thread *owner;
    char path[VFS_PATH];
    BootFile bf;
    u64 pages;
} s_img[NIMG];

static int img_is_active(Thread *t)
{
    for (int i = 0; i < NIMG_ACTIVE; i++) {
        if (s_img_active[i] == t) {
            return 1;
        }
    }
    return 0;
}

void img_begin(void)
{
    if (g_proc) {
        kmutex_lock(&g_proc->loader_mtx);
    }

    for (;;) {
        for (int i = 0; i < NIMG_ACTIVE; i++) {
            if (!s_img_active[i]) {
                s_img_active[i] = g_thread;
                return;
            }
        }
        sched_sleep(s_img_active, 0);
    }
}

void img_end(void)
{
    for (int i = 0; i < NIMG; i++) {
        if (s_img[i].owner == g_thread) {
            if (s_img[i].pages) {
                dma_free(s_img[i].bf.data, s_img[i].pages);
                s_img[i].pages = 0;
            }

            s_img[i].owner = NULL;
        }
    }
    for (int i = 0; i < NIMG_ACTIVE; i++) {
        if (s_img_active[i] == g_thread) {
            s_img_active[i] = NULL;
            sched_wake(s_img_active);
            break;
        }
    }

    if (g_proc) {
        kmutex_unlock(&g_proc->loader_mtx);
    }
}

/* The file at a full path as a BootFile: immutable boot ramdisk files (including
   kexec overlays) always take precedence over writable C:\PetraOS\system\ copies;
   non-ramdisk disk files on C:/W: are read into memory in 512 KB chunks. */
static const BootFile *img_at(const char *full)
{
    VFile v;
    int slot = -1;

    if (is_win_cmd_alias(full)) {
        full = "C:\\PetraOS\\system\\cmd.exe";
    }

    if (full[0] == 'C') {
        const BootFile *rf = ram_at(full);
        if (rf) {
            return rf;
        }

        FsStat st;

        int se = fs_mounted() ? fs_stat(full + 2, &st) : FS_ENOENT;
        if (se != FS_OK || (st.attr & FS_ATTR_DIR)) {
            return NULL;
        }
    }

    if (!img_is_active(g_thread)) {
        return NULL;
    }

    for (int i = 0; i < NIMG; i++) {
        if (!s_img[i].owner) {
            if (slot < 0) {
                slot = i;
            }
        } else if (s_img[i].owner == g_thread && s_img[i].pages && !kstricmp(s_img[i].path, full)) {
            return &s_img[i].bf;
        }
    }

    if (slot < 0) {
        kprintf("file32: image cache full (%u)\n", NIMG);
        return NULL;
    }

    s_img[slot].owner = g_thread;
    s_img[slot].pages = 0;
    s_img[slot].path[0] = 0;

    if (open_full(full, 0, 0, &v) != FS_OK) {
        s_img[slot].owner = NULL;
        return NULL;
    }

    u64 size = vsize(&v), pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;

    u8 *data = size && size <= IMG_MAX ? (u8 *)dma_alloc(pages, 1, DMA_HIGH, NULL) : NULL;
    if (data) {
        /* Read in 512 KB chunks so fs_read/ntfs_read releases its volume mutex
           between chunks and other apps (Files, desktop menu) never stall for seconds. */
        u64 done = 0;
        while (done < size) {
            u64 chunk = size - done;
            if (chunk > (512ull << 10)) {
                chunk = 512ull << 10;
            }

            if (vread(&v, done, data + done, chunk) != (i64)chunk) {
                dma_free(data, pages);
                data = NULL;
                break;
            }

            done += chunk;

            if (this_cpu()->need_resched) {
                sched_yield();
            }
        }
    }

    vclose(&v);

    if (!data) {
        s_img[slot].owner = NULL;
        return NULL;
    }

    char dir[VFS_PATH];
    kstrlcpy(s_img[slot].path, full, VFS_PATH);
    kstrlcpy(s_img[slot].bf.name, split(full, dir), MAX_NAME);
    s_img[slot].bf.data = data;
    s_img[slot].bf.size = size;
    s_img[slot].pages = pages;
    return &s_img[slot].bf;
}

/* A program or DLL by name. With a path: that file. Without: standard search order. */
const BootFile *fs_find(const char *name)
{
    char full[VFS_PATH];
    const BootFile *f = NULL;
    for (const char *p = name; *p; p++) {
        if (is_sep(*p) || *p == ':') {
            return vfs_full(name, full) ? img_at(full) : NULL;
        }
    }
    return vfs_search_dirs(name, NULL, full, &f, 1) ? f : NULL;
}

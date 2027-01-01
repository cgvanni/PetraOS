/* kmain.c -- kernel entry, panic, boot-volume lookup and the command shell. */
#include "kernel.h"
#include "file32.h"
#include "amdgpu.h"
#include "nvgpu.h"
#include "gpudev.h"
#include "net.h"
#include "wifi.h"
#include "gui.h"
#include "audio.h"
#include "dev.h"
#include "kexec.h"
#include "bootstate.h"

void proc_list(void);                /* proc.c */
void proc_list_ex(int show_threads); /* proc.c */
void wm_stats(void);                 /* wm.c */
void wm_gpu_cmd(const char *arg);    /* wm.c */

u8 g_bootstack[BOOTSTACK_SIZE];
int g_installer_mode;

const BootFile *ram_find(const char *name)
{
    for (u32 i = 0; i < g_boot.nfiles; i++) {
        if (kstricmp(g_boot.files[i].name, name) == 0) {
            return &g_boot.files[i];
        }
    }
    return NULL;
}

NORETURN void panic(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    cpu_stop_others(); /* NMI: the other CPUs halt, the output stays readable */
    gpudev_panic_restore_gop();
    con_panic();
    con_set_attr(0x4F);
    kprintf("\nKERNEL PANIC: %s\n", buf);
    for (;;) {
        _disable();
        __halt();
    }
}

static u32 parse_mode_decimal(const char **cursor)
{
    u32 value = 0u;

    while (**cursor >= '0' && **cursor <= '9') {
        value = value * 10u + (u32)(**cursor - '0');
        (*cursor)++;
    }

    return value;
}

static int parse_display_mode_spec(const char *arg, u32 *width_out, u32 *height_out, u32 *hz_out)
{
    const char *cursor = arg;
    u32 width = parse_mode_decimal(&cursor);

    if (*cursor != 'x' && *cursor != 'X') {
        return 0;
    }

    cursor++;
    u32 height = parse_mode_decimal(&cursor);
    u32 hz = 0u;

    if (*cursor == '@') {
        cursor++;
        hz = parse_mode_decimal(&cursor);
    }

    if (*cursor != '\0' || width < (u32)DISP_MIN_MODE_WIDTH || height < (u32)DISP_MIN_MODE_HEIGHT) {
        return 0;
    }

    *width_out = width;
    *height_out = height;
    *hz_out = hz;
    return 1;
}

static void print_display_revert_error(int status)
{
    if (status == WM_DISP_REVERT_TIMEOUT) {
        kprintf("  Display revert timed out waiting for the window manager.\n");
    } else if (status == WM_DISP_REVERT_NO_BASELINE) {
        kprintf("  Nothing to revert (no saved display baseline).\n");
    } else {
        kprintf("  Display hardware restore failed (timing remains modified).\n");
    }
}

static void cmd_gpu_mode(const char *arg)
{
    const GpuDisplayOps *display = gpudev_display();

    if (!display->is_active()) {
        kprintf("  GPU display backend not active.\n");
        return;
    }

    if (arg && kstrcmp(arg, "revert") == 0) {
        int revert_status = wm_revert_display_mode();

        if (revert_status != WM_DISP_REVERT_OK) {
            print_display_revert_error(revert_status);
        }

        return;
    }

    if (!arg || !*arg || kstrcmp(arg, "list") == 0) {
        if (display->list_modes) {
            display->list_modes();
        } else {
            kprintf("  Display mode listing not available.\n");
        }

        return;
    }

    u32 width = 0u;
    u32 height = 0u;
    u32 hz = 0u;

    if (!parse_display_mode_spec(arg, &width, &height, &hz)) {
        kprintf("  Usage: gpu mode <WxH[@Hz]> | gpu mode list | gpu mode revert\n");
        return;
    }

    if (!wm_set_display_mode(width, height, hz)) {
        kprintf("  gpu mode: switch to %ux%u @ %u Hz failed\n", width, height, hz);
    }
}

static void cmd_gpu_hz(const char *arg)
{
    if (arg && kstrcmp(arg, "revert") == 0) {
        int revert_status = wm_revert_display_mode();

        if (revert_status != WM_DISP_REVERT_OK) {
            print_display_revert_error(revert_status);
        }

        return;
    }

    const GpuDisplayOps *display = gpudev_display();

    if (!display->is_active()) {
        kprintf("  GPU display backend not active.\n");
        return;
    }

    if (!arg || !*arg || kstrcmp(arg, "list") == 0) {
        if (display->list_rates) {
            display->list_rates();
        } else if (display->list_modes) {
            display->list_modes();
        } else {
            kprintf("  Display refresh listing not available.\n");
        }

        return;
    }

    const char *cursor = arg;
    u32 hz = parse_mode_decimal(&cursor);

    if (*cursor != '\0' || hz < (u32)DISP_MIN_REFRESH_HZ || hz > (u32)DISP_MAX_REFRESH_HZ) {
        kprintf("  Usage: gpu hz <rate> | gpu hz list | gpu hz revert\n");
        return;
    }

    if (!wm_set_display_mode(0u, 0u, hz)) {
        kprintf("  gpu hz: switch to %u Hz failed\n", hz);
    }
}

/* ---------------------------------------------------------------- shell */

static void cmd_help(void)
{
    con_puts(
        "Commands:\n"
        "  dir [path]       list directory        cd [path] | C: | W: | X:  change dir\n"
        "  copy <src> <dst> copy a file           ren <src> <dst>      rename/move\n"
        "  del <file>       delete a file         mkdir | rmdir <dir>\n"
        "  disk | lspci [-v] | usb   disk | PCI | USB    gpu [cmd] | diag  RX 6900 XT\n"
        "  files | edit | monitor    GUI apps            mmtest | gputest  self-tests\n"
        "  <name> [args]    run a program or .bat/.cmd/.sh script (& for background)\n"
        "  echo <text>      print text            peinfo <file>        dump PE info\n"
        "  ps | kill <pid|name> | wm | cpus   processes | kill | windows | processors\n"
        "  term [N]         list the terminals | print the screen of terminal N\n"
        "  net [dhcp | static [ethN] <ip> <mask> <gateway> <dns> | dns <ip>[:port]]   network\n"
        "  wifi [status | scan | connect <ssid> [pass] | disconnect | diag | test]    Wi-Fi\n"
        "  ping <name|ip> [count]    nslookup <name>\n"
        "  mem | uptime | dmesg      memory | uptime | boot log\n"
        "  limits                    how full the fixed tables of each program got\n"
        "  stubs                     list stub API calls recorded since boot\n"
        "  perf [seconds] | start | stop   where the time goes: CPUs, kernel lock, system calls\n"
        "  dev [on [port] [--allow-hw] | off | status | key]   opt-in LAN dev/remote mode\n"
        "  reload [C:\\BOOTX64.EFI]   hot-reload kernel in RAM\n"
        "  screenshot [path]         save PNG screenshot to C:\\screenshots\\\n"
        "  cls | ver | reboot | shutdown | help\n"
        "Tab: Autocomplete paths/cmds.  Scroll: Wheel/PgUp/PgDn.  History: Up/Down.  Kill: "
        "Ctrl+C.\n");
}

static const char *fs_strerror(int e)
{
    switch (e) {
    case FS_ENOENT: return "not found";
    case FS_EEXIST: return "already exists";
    case FS_ENOSPC: return "the disk is full";
    case FS_EINVAL: return "invalid name";
    case FS_ENOTDIR: return "not a directory";
    case FS_EISDIR: return "is a directory";
    case FS_ENOTEMPTY: return "the directory is not empty";
    case FS_EBUSY: return "the file is in use";
    case FS_ENOMEM: return "out of memory";
    case FS_ENODEV: return "there is no disk volume (C:)";
    case VFS_EROFS: return "read-only or protected system path";
    }
    return "I/O error";
}

/* Next argument of a command line: blank separated, or "in quotes". */
static const char *next_arg(const char *s, char *out, usize cap)
{
    usize n = 0;
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    char q = *s == '"' ? *s++ : ' ';
    while (*s && *s != q && !(q == ' ' && *s == '\t')) {
        if (n + 1 < cap) {
            out[n++] = *s;
        }

        s++;
    }

    if (*s == '"') {
        s++;
    }

    out[n] = 0;
    return s;
}

static void cmd_dir(const char *args)
{
    char path[VFS_PATH], full[VFS_PATH];
    const char *pat = "*";
    FsStat st;
    u64 cookie = 0, total = 0, vol_total, vol_free;
    u32 files = 0, dirs = 0;
    int r;
    next_arg(args, path, sizeof path);

    if (!vfs_full(path, full)) {
        kprintf("dir: %s: invalid path\n", path);
        return;
    }

    /* Not a directory: a file name or a pattern like *.exe in its directory. */
    if (vfs_stat(full, &st) != FS_OK || !(st.attr & FS_ATTR_DIR)) {
        char *cut = full;
        for (char *c = full; *c; c++) {
            if (*c == '\\') {
                cut = c;
            }
        }
        kstrlcpy(path, cut + 1, sizeof path);
        pat = path;
        cut[cut == full + 2] = 0; /* keep the backslash of a root */
    }

    kprintf(" Directory of %s\n", full);
    while ((r = vfs_readdir(full, &cookie, &st)) > 0) {
        if (!vfs_match(pat, st.name)) {
            continue;
        }

        if (st.attr & FS_ATTR_DIR) {
            kprintf("  %-24s    <DIR>\n", st.name);
            dirs++;
        } else {
            kprintf("  %-24s %11llu bytes\n", st.name, st.size);
            total += st.size;
            files++;
        }

        if (input_interrupted()) {
            break;
        }
    }

    if (r < 0) {
        kprintf("dir: %s: %s\n", full, fs_strerror(r));
        return;
    }

    kprintf("  %u file(s), %llu bytes", files, total);

    if (dirs) {
        kprintf(", %u dir(s)", dirs);
    }

    if (full[0] == 'C' && vfs_usage(full, &vol_total, &vol_free) == FS_OK) {
        kprintf(", %llu MB free", vol_free >> 20);
    } else if (full[0] == 'W' && vfs_usage(full, &vol_total, &vol_free) == FS_OK) {
        kprintf(", %llu MB (READ-ONLY)", vol_total >> 20);
    } else if (full[0] >= 'D' && full[0] <= 'K' &&
               vfs_usage(full, &vol_total, &vol_free) == FS_OK) {
        kprintf(", %llu MB, %llu MB free (READ-ONLY)", vol_total >> 20, vol_free >> 20);
    }

    kprintf("\n");
}

static void cmd_cd(const char *args)
{
    char path[VFS_PATH];
    int e;
    next_arg(args, path, sizeof path);

    if (path[0] && (e = vfs_chdir(path)) != FS_OK) {
        kprintf("cd: %s: %s\n", path, fs_strerror(e));
    } else {
        kprintf("  %s\n", vfs_cwd());
    }
}

/* del, mkdir, rmdir: what = 0, 1, 2. */
static void cmd_path(const char *cmd, const char *args, int what)
{
    char path[VFS_PATH];
    next_arg(args, path, sizeof path);

    if (!path[0]) {
        kprintf("usage: %s <name>\n", cmd);
        return;
    }

    int e = what == 1 ? vfs_mkdir(path) : vfs_remove(path, what == 2);
    if (e != FS_OK) {
        kprintf("%s: %s: %s\n", cmd, path, fs_strerror(e));
    }
}

static u32 s_last_exit[MAX_CONSOLES];
/* Per console: 0 = local interactive, 1 = Dev Mode EXEC, 2 = menu script (apps.cfg),
   3 = local console line typed after injected input, 4 = writable disk script. */
static u8 s_remote[MAX_CONSOLES], s_blocked[MAX_CONSOLES];
static int shell_path_is_protected_full(const char *full, int protect_petraos_root);
static int shell_path_is_read_protected_full(const char *full);

/* copy and ren. A directory as the target means "into it, same name". */
static void cmd_two(const char *cmd, const char *args, int copy)
{
    char from[VFS_PATH], to[VFS_PATH], full[VFS_PATH], into[VFS_PATH + MAX_NAME];
    FsStat st;
    u64 bytes = 0, t0 = time_us();
    args = next_arg(args, from, sizeof from);
    next_arg(args, to, sizeof to);

    if (!from[0] || !to[0]) {
        kprintf("usage: %s <from> <to>\n", cmd);
        return;
    }

    /* ren with a bare new name: the file stays in its directory. */
    int bare = !copy;
    for (const char *c = to; *c; c++) {
        if (*c == '\\' || *c == '/' || *c == ':') {
            bare = 0;
        }
    }

    if (bare && vfs_full(from, full)) {
        char *cut = full;
        for (char *c = full; *c; c++) {
            if (*c == '\\') {
                cut = c + 1;
            }
        }
        *cut = 0;
        ksnprintf(into, sizeof into, "%s%s", full, to);

        if (kstrlen(into) < VFS_PATH) {
            kstrlcpy(to, into, sizeof to);
        }
    }

    if (vfs_stat(to, &st) == FS_OK && (st.attr & FS_ATTR_DIR) && vfs_full(from, full)) {
        const char *base = full;
        for (const char *c = full; *c; c++) {
            if (*c == '\\') {
                base = c + 1;
            }
        }
        ksnprintf(into, sizeof into, "%s\\%s", to, base);

        if (kstrlen(into) < VFS_PATH) {
            kstrlcpy(to, into, sizeof to);
        }
    }

    int con = con_current_id();
    if (s_remote[con] && (s_remote[con] == 2 || s_remote[con] == 4 || !dev_allow_hw())) {
        char f_from[VFS_PATH], f_to[VFS_PATH];
        int ok_from = vfs_full(from, f_from);

        int ok_to = vfs_full(to, f_to);
        if (!ok_from || !ok_to || shell_path_is_protected_full(f_to, 1) ||
            (!copy && shell_path_is_protected_full(f_from, 1)) ||
            shell_path_is_read_protected_full(f_from)) {
            kprintf("dev: blocked: %s cannot access protected/private files without 'dev on "
                    "--allow-hw'\n",
                    cmd);
            s_blocked[con] = 1;
            return;
        }
    }

    int e = copy ? vfs_copy(from, to, 0, &bytes) : vfs_rename(from, to);
    if (e != FS_OK) {
        kprintf("%s: %s\n", cmd, fs_strerror(e));
    } else if (copy) {
        u64 ms = (time_us() - t0) / 1000;
        kprintf("  %llu bytes copied in %llu ms", bytes, ms);

        if (ms >= 20) {
            kprintf(" (%llu MB/s)", bytes * 1000 / ms >> 20);
        }

        kprintf("\n");
    }
}

static void cmd_disk(void)
{
    u64 total, avail;

    if (!disk_count()) {
        kprintf("  no disk\n");
        return;
    }

    disk_list();

    if (vfs_usage("C:\\", &total, &avail) == FS_OK) {
        kprintf("  C: exFAT volume \"%s\" (%s), %llu MB, %llu MB free\n", fs_label(),
                disk_active_name(), total >> 20, avail >> 20);
    } else {
        kprintf("  no exFAT volume mounted\n");
    }

    exfat_ro_list();

    if (ntfs_mounted() && vfs_usage("W:\\", &total, &avail) == FS_OK) {
        kprintf("  W: NTFS volume \"%s\" (%s, READ-ONLY), %llu MB\n", ntfs_label(),
                ntfs_disk_name(), total >> 20);
    } else if (disk_has_ntfs_candidate()) {
        kprintf("  W: NTFS volume (off -- enable in Files, Settings -> Security, or 'privacy "
                "windows on')\n");
    }
}

static const char *slot_state_str(u8 st)
{
    switch (st) {
    case PETRA_SLOT_EMPTY: return "empty";
    case PETRA_SLOT_TRIAL: return "trial";
    case PETRA_SLOT_GOOD: return "good";
    case PETRA_SLOT_FAILED: return "failed";
    }
    return "unknown";
}

static void cmd_bootstate(void)
{
    PetraBootState st;
    int slot = -1;
    char dname[16];

    if (g_installer_mode) {
        kprintf("  mode: installer (PETRA_INSTALL marker present)\n");
    }

    if (!bootstate_get(&st, &slot, dname)) {
        kprintf("  boot: live/USB (no A/B State partition on boot disk)\n");
        return;
    }

    kprintf("  boot: installed on %s, running slot %c, active=%c, seq=%llu\n", dname,
            slot == 0 ? 'A' : 'B', st.active_slot == 0 ? 'A' : 'B', st.seq);
    for (int i = 0; i < 2; i++) {
        kprintf("  slot %c: %-6s tries=%u ver=\"%s\"\n", i == 0 ? 'A' : 'B',
                slot_state_str(st.slot[i].state), (u32)st.slot[i].tries_left,
                st.slot[i].version[0] ? st.slot[i].version : "");
    }

    if (st.last_failed_slot == PETRA_SLOT_A || st.last_failed_slot == PETRA_SLOT_B) {
        kprintf("  last_failed: slot %c ver=\"%s\" reason=%u\n",
                st.last_failed_slot == 0 ? 'A' : 'B',
                st.last_failed_ver[0] ? st.last_failed_ver : "", st.last_failed_reason);
    }
}

static int s_boot_confirm_chan;
static int s_boot_confirm_running;

/* Background thread: once the desktop, WM heartbeat, and C: mount have all run
   normally for PETRA_MARK_GOOD_SEC seconds, confirm a TRIAL A/B slot as GOOD.
   Retries with backoff on transient State write/flush failures. */
static void boot_confirm_thread(void *arg)
{
    (void)arg;
    u64 healthy_since = 0;
    u64 last_hb = g_wm_heartbeat;
    u64 last_hb_tick = g_ticks;
    u32 backoff_sec = 5;

    while (!g_installer_mode && !g_boot.boot_from_kexec && bootstate_needs_confirm()) {
        u64 now = g_ticks;

        u64 hb = g_wm_heartbeat;
        if (hb != last_hb) {
            last_hb = hb;
            last_hb_tick = now;
        }

        int wm_alive = (hb > 0) && ((now - last_hb_tick) <= (u64)5 * HZ);
        if (g_gui && fs_mounted() && wm_alive) {
            if (!healthy_since) {
                healthy_since = now;
            }

            if ((now - healthy_since) >= (u64)PETRA_MARK_GOOD_SEC * HZ) {
                if (bootstate_mark_good()) {
                    break;
                }

                /* Transient State write/flush error: retry with bounded backoff. */
                sched_sleep(&s_boot_confirm_chan, (u64)backoff_sec * HZ);

                if (backoff_sec < 30) {
                    backoff_sec *= 2;

                    if (backoff_sec > 30) {
                        backoff_sec = 30;
                    }
                }

                continue;
            }
        } else {
            healthy_since = 0;
        }

        sched_sleep(&s_boot_confirm_chan, HZ / 2);
    }
    s_boot_confirm_running = 0;
}

void boot_confirm_kick(void)
{
    if (g_installer_mode || g_boot.boot_from_kexec) {
        return;
    }

    if (!bootstate_needs_confirm()) {
        return;
    }

    if (!s_boot_confirm_running) {
        s_boot_confirm_running = 1;

        if (!thread_create("boot-confirm", boot_confirm_thread, NULL, NULL, as_kernel(), 1)) {
            s_boot_confirm_running = 0;
        }
    } else {
        sched_wake(&s_boot_confirm_chan);
    }
}

static void cmd_dmesg(const char *args)
{
    char tok[64], path[VFS_PATH], full[VFS_PATH];
    const char *rest = next_arg(args, tok, sizeof tok);

    if (kstricmp(tok, "save") == 0) {
        next_arg(rest, path, sizeof path);

        if (!path[0]) {
            kstrlcpy(path, "C:\\boot.log", sizeof path);
        }

        if (!vfs_full(path, full) || full[0] != 'C' || full[1] != ':' || full[2] != '\\' ||
            !full[3]) {
            kprintf("dmesg: invalid path %s\n", path);
            return;
        }

        int con = con_current_id();
        if (s_remote[con] && (s_remote[con] == 2 || s_remote[con] == 4 || !dev_allow_hw()) &&
            shell_path_is_protected_full(full, 1)) {
            kprintf("dev: blocked: writing to C:\\PetraOS\\system, kexec, dev.key, or .efi files "
                    "is not allowed\n");
            s_blocked[con] = 1;
            s_last_exit[con] = DEV_EXIT_BLOCKED;
            return;
        }

        char *tmp = (char *)pages_alloc(8, 0);
        if (!tmp) {
            kprintf("dmesg: out of memory\n");
            return;
        }

        usize n = dmesg_copy(tmp, 8 * PAGE_SIZE);
        FsFile *f = NULL;

        int r = fs_open(full + 2, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &f);
        if (r == FS_OK) {
            i64 w = fs_write(f, 0, tmp, n);
            fs_close(f);

            if (w >= 0) {
                kprintf("dmesg: saved %llu bytes to %s\n", (u64)w, full);
            } else {
                kprintf("dmesg: write error (%s)\n", fs_strerror((int)w));
            }
        } else {
            kprintf("dmesg: cannot open %s (%s)\n", full, fs_strerror(r));
        }

        pages_free(tmp, 8);
        return;
    }

    dmesg_dump();
}

static void cmd_mem(void)
{
    u64 f = mm_free_pages(), t = mm_total_pages();
    kprintf("  %llu KB free of %llu KB (%llu pages in use, %llu committed pages not used yet)\n",
            f * 4, t * 4, t - f, mm_charged_pages());
}

static void cmd_screenshot(const char *args)
{
    char path[VFS_PATH], full[VFS_PATH], saved[VFS_PATH];
    u64 bytes = 0;
    next_arg(args, path, sizeof path);
    const char *target = NULL;

    if (path[0]) {
        if (!vfs_full(path, full) || full[0] != 'C' || full[1] != ':' || full[2] != '\\' ||
            !full[3]) {
            kprintf("screenshot: invalid path %s\n", path);
            return;
        }

        int con = con_current_id();
        if (s_remote[con] && (s_remote[con] == 2 || s_remote[con] == 4 || !dev_allow_hw()) &&
            shell_path_is_protected_full(full, 1)) {
            kprintf("dev: blocked: writing to C:\\PetraOS\\system, kexec, dev.key, or .efi files "
                    "is not allowed\n");
            s_blocked[con] = 1;
            s_last_exit[con] = DEV_EXIT_BLOCKED;
            return;
        }

        target = full;
    }

    int r = desktop_screenshot_sync(target, saved, sizeof saved, &bytes);
    if (r == FS_OK) {
        kprintf("screenshot: saved %s (%dx%d, %llu bytes)\n", saved, g_scr_w, g_scr_h, bytes);
    } else {
        kprintf("screenshot: failed (%s)\n", fs_strerror(r));
    }
}

/* ---------------------------------------------------------- network */

static const char *net_strerror(int e)
{
    switch (e) {
    case NE_NOTFOUND: return "the name does not exist";
    case NE_NODATA: return "the name has no IPv4 address";
    case NE_DNSFAIL: return "no answer from the DNS servers";
    case NE_NOSERVER: return "no DNS server is configured";
    case NE_NETUNREACH: return "no route to the address";
    case NE_HOSTUNREACH: return "host unreachable";
    case NE_NOBUFS: return "a table is full";
    case NE_INVAL: return "invalid argument";
    }
    return "error";
}

static int ip_arg(const char *s, u32 *ip)
{
    const char *end;
    *ip = net_parse_ip(s, &end);
    return end && !*end;
}

static void cmd_net(const char *args)
{
    char w[6][40];
    u32 v[4];
    int n = 0, ifx = 1, k;
    for (; n < 6; n++) {
        args = next_arg(args, w[n], sizeof w[n]);

        if (!w[n][0]) {
            break;
        }
    }

    if (!n) {
        net_list();
        return;
    }

    if (!kstricmp(w[0], "dhcp")) {
        if (net_start_dhcp(-1) < 0) {
            kprintf("net: there is no network device\n");
        } else {
            kprintf("net: DHCP started\n");
        }

        return;
    }

    if (!kstricmp(w[0], "static")) {
        k = 1;

        if (n == 6) {
            if ((ifx = net_ifindex(w[1])) < 1) {
                kprintf("net: %s: no such device\n", w[1]);
                return;
            }

            k = 2;
        }

        if (n - k == 4 && ip_arg(w[k], &v[0]) && ip_arg(w[k + 1], &v[1]) &&
            ip_arg(w[k + 2], &v[2]) && ip_arg(w[k + 3], &v[3])) {
            if (net_set_static(ifx, v[0], v[1], v[2], v[3]) < 0) {
                kprintf(
                    "net: no such device, or the address, mask and gateway do not fit together\n");
            }

            return;
        }
    } else if (!kstricmp(w[0], "dns") && n == 2) {
        const char *end;
        u32 ip = net_parse_ip(w[1], &end), port = 53;

        if (end && *end == ':') {
            port = 0;
            for (end++; *end >= '0' && *end <= '9' && port < 65536; end++) {
                port = port * 10 + (u32)(*end - '0');
            }

            if (*end || !port || port > 65535) {
                end = NULL;
            }
        }

        if (end && !*end) {
            net_set_dns(ip, (u16)port);
            return;
        }
    }

    kprintf("usage: net | net dhcp | net static [ethN] <ip> <mask> <gateway> <dns> | net dns "
            "<ip>[:port]\n");
}

static void cmd_ping(const char *args)
{
    char name[256], cnt[16];
    u8 data[56], buf[128];
    u32 ip, from, count = 4, sent = 0, got = 0;
    int r, id;
    args = next_arg(args, name, sizeof name);
    next_arg(args, cnt, sizeof cnt);

    if (cnt[0]) {
        count = 0;
        for (const char *c = cnt; *c >= '0' && *c <= '9' && count < 100000; c++) {
            count = count * 10 + (u32)(*c - '0');
        }
    }

    if (!name[0] || !count) {
        kprintf("usage: ping <name|ip> [count]\n");
        return;
    }

    if ((r = dns_resolve(name, &ip, 1)) < 1) {
        kprintf("ping: %s: %s\n", name, net_strerror(r));
        return;
    }

    if ((id = ns_open(NS_ICMP)) < 0) {
        kprintf("ping: %s\n", net_strerror(id));
        return;
    }

    for (u32 i = 0; i < sizeof data; i++) {
        data[i] = (u8)(0x20 + i);
    }
    kprintf("  ping %u.%u.%u.%u with %u bytes of data\n", ip >> 24, (ip >> 16) & 255,
            (ip >> 8) & 255, ip & 255, (u32)sizeof data);
    input_clear_interrupt();
    for (u32 seq = 1; seq <= count && !input_interrupted(); seq++) {
        u64 t0 = time_us(), end = g_ticks + HZ;
        int ok = 0;

        r = (int)ns_send(id, data, sizeof data, ip, (u16)seq);
        if (r < 0) {
            kprintf("  seq=%u: %s\n", seq, net_strerror(r));
            break;
        }

        sent++;
        while (!ok && g_ticks < end && !input_interrupted()) {
            u16 rseq;
            u32 full;

            i64 n = ns_recv(id, buf, sizeof buf, 0, &from, &rseq, &full);
            if (n >= 0 && rseq == seq && full == sizeof data && !memcmp(buf, data, sizeof data)) {
                u64 us = time_us() - t0;
                kprintf("  reply from %u.%u.%u.%u: seq=%u bytes=%u time=%llu.%03llu ms\n",
                        from >> 24, (from >> 16) & 255, (from >> 8) & 255, from & 255, seq, full,
                        us / 1000, us % 1000);
                got++;
                ok = 1;
            } else if (n == NE_WOULDBLOCK) {
                sched_block(ns_chan(id), end - g_ticks);
            }
        }

        if (!ok && !input_interrupted()) {
            kprintf("  seq=%u: no reply within 1 s\n", seq);
        }

        while (seq < count && g_ticks < end && !input_interrupted()) {
            sched_block((void *)cmd_ping, end - g_ticks); /* nobody wakes it: a sleep */
        }
    }
    ns_close(id, 0);
    kprintf("  %u sent, %u received\n", sent, got);
}

static void cmd_nslookup(const char *args)
{
    char name[256];
    u32 a[MAX_DNS_ADDRS];
    int n;
    next_arg(args, name, sizeof name);

    if (!name[0]) {
        kprintf("usage: nslookup <name>\n");
        return;
    }

    if ((n = dns_resolve(name, a, MAX_DNS_ADDRS)) < 0) {
        kprintf("nslookup: %s: %s\n", name, net_strerror(n));
        return;
    }

    for (int i = 0; i < n; i++) {
        kprintf("  %s: %u.%u.%u.%u\n", name, a[i] >> 24, (a[i] >> 16) & 255, (a[i] >> 8) & 255,
                a[i] & 255);
    }
}

static void cmd_reboot(void)
{
    kprintf("Rebooting...\n");
    dev_stop();
    fs_sync();
    acpi_reboot();
}

static void cmd_shutdown(void)
{
    kprintf("Shutting down...\n");
    dev_stop();
    fs_sync();
    acpi_shutdown();
}

static void shell_exec(char *line, int depth);

static int is_script_ext(const char *path)
{
    usize n = kstrlen(path);
    if (n >= 4 && (kstricmp(path + n - 4, ".bat") == 0 || kstricmp(path + n - 4, ".cmd") == 0)) {
        return 1;
    }

    if (n >= 3 && kstricmp(path + n - 3, ".sh") == 0) {
        return 1;
    }

    return 0;
}

static int find_script(const char *name, char *resolved)
{
    static const char *exts[] = {".bat", ".cmd", ".sh"};
    FsStat st;

    if (is_script_ext(name)) {
        if (vfs_full(name, resolved) && vfs_stat(resolved, &st) == FS_OK &&
            !(st.attr & FS_ATTR_DIR)) {
            return 1;
        }
    } else {
        char cand[VFS_PATH];
        for (int i = 0; i < 3; i++) {
            kstrlcpy(cand, name, sizeof cand);
            usize l = kstrlen(cand);
            kstrlcpy(cand + l, exts[i], sizeof cand - l);

            if (vfs_full(cand, resolved) && vfs_stat(resolved, &st) == FS_OK &&
                !(st.attr & FS_ATTR_DIR)) {
                return 1;
            }
        }
    }

    int has_sep = 0;
    for (usize i = 0; name[i]; i++) {
        if (name[i] == '\\' || name[i] == '/' || name[i] == ':') {
            has_sep = 1;
            break;
        }
    }

    if (!has_sep) {
        char cand[VFS_PATH];

        if (is_script_ext(name)) {
            ksnprintf(cand, sizeof cand, "C:\\PetraOS\\system\\%s", name);

            if (vfs_stat(cand, &st) == FS_OK && !(st.attr & FS_ATTR_DIR)) {
                kstrlcpy(resolved, cand, VFS_PATH);
                return 1;
            }
        } else {
            for (int i = 0; i < 3; i++) {
                ksnprintf(cand, sizeof cand, "C:\\PetraOS\\system\\%s%s", name, exts[i]);

                if (vfs_stat(cand, &st) == FS_OK && !(st.attr & FS_ATTR_DIR)) {
                    kstrlcpy(resolved, cand, VFS_PATH);
                    return 1;
                }
            }
        }
    }

    return 0;
}

static void run_script(const char *path, int depth)
{
    if (depth >= 8) {
        kprintf("script: max nesting depth reached (%s)\n", path);
        return;
    }

    char *data = (char *)pages_alloc(16, 0);
    if (!data) {
        kprintf("script: out of memory\n");
        return;
    }

    i64 sz = vfs_read_file(path, data, 16 * PAGE_SIZE - 1);
    if (sz < 0) {
        kprintf("script: cannot read %s (%s)\n", path, fs_strerror((int)sz));
        pages_free(data, 16);
        return;
    }

    data[sz] = 0;
    /* SEC-2: scripts on writable storage cannot invoke privileged kernel commands
       (reload/kexec/dev/format) even when launched from a local console. */
    int con = con_current_id();

    int prev_remote = s_remote[con];
    if (prev_remote == 0) {
        s_remote[con] = 4;
    }

    input_clear_interrupt();
    char cmd[512];
    i64 pos = 0;
    while (pos < sz && !input_interrupted()) {
        usize n = 0;
        while (pos < sz && data[pos] != '\n' && data[pos] != '\r') {
            if (n + 1 < sizeof cmd) {
                cmd[n++] = data[pos];
            }

            pos++;
        }
        while (pos < sz && (data[pos] == '\r' || data[pos] == '\n')) {
            pos++;
        }
        cmd[n] = 0;
        char *p = cmd;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (!*p || *p == '#' || (p[0] == ':' && p[1] == ':')) {
            continue;
        }

        if (kstrnicmp(p, "rem", 3) == 0 && (p[3] == 0 || p[3] == ' ' || p[3] == '\t')) {
            continue;
        }

        int quiet = 0;

        if (*p == '@') {
            quiet = 1;
            p++;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
        }

        if (!*p) {
            continue;
        }

        if (!quiet) {
            con_set_attr(0x08);
            kprintf("> %s\n", p);
            con_set_attr(0x07);
        }

        shell_exec(p, depth + 1);
    }
    s_remote[con] = prev_remote;
    pages_free(data, 16);
}

void shell_run_script_file_ex(const char *path, int remote_mode)
{
    if (!path || !*path) {
        return;
    }

    char full[VFS_PATH];

    if (!vfs_full(path, full)) {
        return;
    }

    int cid = con_open();
    if (cid < 0) {
        kprintf("script: no free console slot for %s\n", full);
        return;
    }

    int prev_con = g_thread->con;
    g_thread->con = cid;

    vfs_chdir("C:\\");
    const char *sep = NULL;
    for (const char *p = full; *p; p++) {
        if (*p == '\\' || *p == '/') {
            sep = p;
        }
    }

    if (sep) {
        char dir[VFS_PATH];

        usize dl = (usize)(sep - full);
        if (dl == 2 && full[1] == ':') {
            dl = 3; /* keep root backslash, e.g. "C:\" */
        }

        if (dl >= sizeof dir) {
            dl = sizeof dir - 1;
        }

        memcpy(dir, full, dl);
        dir[dl] = 0;
        vfs_chdir(dir);
    }

    s_last_exit[cid] = 0;
    s_blocked[cid] = 0;
    s_remote[cid] = (remote_mode == 1) ? 1 : (remote_mode ? 2 : 0);
    run_script(full, 0);
    s_remote[cid] = 0;
    s_blocked[cid] = 0;
    s_last_exit[cid] = 0;

    g_thread->con = prev_con;
    proc_console_close(cid, 1);
    con_close(cid);
}

void shell_run_script_file(const char *path) { shell_run_script_file_ex(path, 0); }

/* line = "prog args..."; first token is the program name or script. */
static void run_program(const char *line, int quiet_if_missing, int background, int depth)
{
    char name[260], resolved[VFS_PATH];
    usize n = 0;

    if (line[0] == '"') {
        usize i = 1;
        while (line[i] && line[i] != '"' && n < sizeof name - 1) {
            name[n++] = line[i++];
        }
    } else {
        while (line[n] && line[n] != ' ' && n < sizeof name - 1) {
            name[n] = line[n];
            n++;
        }
    }

    name[n] = 0;

    if (!n) {
        kprintf("usage: run <program|script> [args]\n");
        return;
    }

    /* SEC-2: do not let a planted C:\cmd.bat shadow a built-in ramdisk executable
       when the user types a bare program name without an explicit script extension. */
    int has_sep = 0;
    for (usize i = 0; name[i]; i++) {
        if (name[i] == '\\' || name[i] == '/' || name[i] == ':') {
            has_sep = 1;
            break;
        }
    }

    int prefer_sys_exe = (!has_sep && !is_script_ext(name));
    if (prefer_sys_exe) {
        char sys_cand[VFS_PATH];
        usize nl = kstrlen(name);
        int has_exe = (nl >= 4 && kstricmp(name + nl - 4, ".exe") == 0);
        ksnprintf(sys_cand, sizeof sys_cand, "C:\\PetraOS\\system\\%s%s", name,
                  has_exe ? "" : ".exe");
        FsStat st;

        if (vfs_stat(sys_cand, &st) == FS_OK && !(st.attr & FS_ATTR_DIR)) {
            kstrlcpy(resolved, sys_cand, sizeof resolved);
            goto spawn_resolved;
        }
    }

    if (find_script(name, resolved)) {
        run_script(resolved, depth);
        return;
    }

    if (!vfs_find_program(name, resolved)) {
        if (quiet_if_missing) {
            kprintf("'%s' is not a command or a program. Try 'help'.\n", name);
        } else {
            kprintf("%s: file not found\n", name);
        }

        s_last_exit[con_current_id()] = 1;
        return;
    }

spawn_resolved:
    input_clear_interrupt();

    struct Process *p = proc_spawn(resolved, line);
    if (p && background) {
        proc_detach(p);
    } else if (p) {
        input_set_fg(p);
        u32 code = proc_wait(p);
        input_set_fg(NULL);
        s_last_exit[con_current_id()] = code;
        con_set_attr(0x08);
        const char *base = resolved;
        for (const char *c = resolved; *c; c++) {
            if (*c == '\\') {
                base = c + 1;
            }
        }
        kprintf("\n[%s exited with code %u (0x%X)]\n", base, code, code);
    } else {
        s_last_exit[con_current_id()] = 1;
    }

    con_set_attr(0x07);
}

static const char *skip_spaces(const char *text) { return kskip_spaces(text); }

/* If line starts with the word cmd, return a pointer to its arguments. */
static const char *match(const char *line, const char *cmd)
{
    usize n = kstrlen(cmd);
    if (kstrnicmp(line, cmd, n) != 0) {
        return NULL;
    }

    if (line[n] != 0 && line[n] != ' ' && line[n] != '\t') {
        return NULL;
    }

    return skip_spaces(line + n);
}

/* Tab autocomplete for paths (C:, W:, X:) and built-in commands/programs. */
static void shell_prompt(void)
{
    con_set_attr(0x0A);
    con_puts("Petra ");
    con_set_attr(0x0B);
    con_puts(vfs_cwd());
    con_set_attr(0x0A);
    con_puts("> ");
    con_set_attr(0x07);
}

static int tab_complete(char *buf, usize cap, usize *len, usize *cur, int *listed)
{
    static char s_cands[64][128];
    static u8 s_is_dir[64];
    static char s_tok[260], s_dir_part[260], s_search[VFS_PATH], s_rep[300];
    static const char *k_builtins[] = {
        "help",       "dir",    "ls",     "cd",     "del",     "mkdir",    "rmdir",  "copy",
        "ren",        "move",   "disk",   "lspci",  "usb",     "gpu",      "diag",   "mem",
        "dmesg",      "stubs",  "limits", "perf",   "mmtest",  "gputest",  "cls",    "clear",
        "ver",        "uptime", "ps",     "kill",   "wm",      "cpus",     "reboot", "shutdown",
        "peinfo",     "run",    "echo",   "net",    "wifi",    "wifitest", "ping",   "nslookup",
        "screenshot", "term",   "dev",    "reload", "privacy", "uitree",   "agent",  "diagapp",
        "tx",         NULL};

    usize n = *len, pos = *cur;
    /* Find token start (respecting an unclosed leading quote for paths with spaces). */
    usize start = 0;
    int in_q = 0, tok_quoted = 0;
    for (usize i = 0; i < pos; i++) {
        if (buf[i] == '"') {
            if (!in_q) {
                in_q = 1;
                start = i;
                tok_quoted = 1;
            } else {
                in_q = 0;
            }
        } else if (!in_q && (buf[i] == ' ' || buf[i] == '\t')) {
            start = i + 1;
            tok_quoted = 0;
        }
    }
    int is_first_tok = 1;
    for (usize i = 0; i < start; i++) {
        if (buf[i] != ' ' && buf[i] != '\t') {
            is_first_tok = 0;
            break;
        }
    }

    usize tstart = tok_quoted ? start + 1 : start;

    usize tlen = pos > tstart ? pos - tstart : 0;
    if (tlen >= sizeof s_tok) {
        tlen = sizeof s_tok - 1;
    }

    memcpy(s_tok, buf + tstart, tlen);
    s_tok[tlen] = 0;

    /* Split token into directory prefix (up to last \, /, or :) and filename prefix. */
    i64 sep = -1;
    for (usize i = 0; i < tlen; i++) {
        if (s_tok[i] == '\\' || s_tok[i] == '/' || s_tok[i] == ':') {
            sep = (i64)i;
        }
    }
    const char *pfx = s_tok;

    if (sep >= 0) {
        usize dlen = (usize)sep + 1;
        memcpy(s_dir_part, s_tok, dlen);
        s_dir_part[dlen] = 0;
        pfx = s_tok + dlen;

        /* If user typed "W:" with no slash, search "W:\" and keep "W:\" as dir_part */
        if (s_dir_part[dlen - 1] == ':' && dlen + 1 < sizeof s_dir_part) {
            s_dir_part[dlen] = '\\';
            s_dir_part[dlen + 1] = 0;
        }
    } else {
        s_dir_part[0] = 0;
    }

    usize pfx_len = kstrlen(pfx);

    int ncand = 0;

    if (vfs_full(s_dir_part[0] ? s_dir_part : ".", s_search)) {
        u64 cookie = 0;
        FsStat st;
        while (ncand < 64 && vfs_readdir(s_search, &cookie, &st) > 0) {
            if (st.name[0] == '.' && (st.name[1] == 0 || (st.name[1] == '.' && st.name[2] == 0))) {
                continue;
            }

            if (pfx_len == 0 || kstrnicmp(st.name, pfx, pfx_len) == 0) {
                kstrlcpy(s_cands[ncand], st.name, sizeof s_cands[ncand]);
                s_is_dir[ncand] = (st.attr & FS_ATTR_DIR) ? 1 : 0;
                ncand++;
            }
        }
    }

    /* First token with no directory separator: also include X:\ programs & built-ins */
    if (is_first_tok && sep < 0) {
        for (int b = 0; k_builtins[b] && ncand < 64; b++) {
            if (pfx_len == 0 || kstrnicmp(k_builtins[b], pfx, pfx_len) == 0) {
                int dup = 0;
                for (int j = 0; j < ncand; j++) {
                    if (kstricmp(s_cands[j], k_builtins[b]) == 0) {
                        dup = 1;
                        break;
                    }
                }

                if (!dup) {
                    kstrlcpy(s_cands[ncand], k_builtins[b], sizeof s_cands[ncand]);
                    s_is_dir[ncand++] = 0;
                }
            }
        }
        u64 cookie = 0;
        FsStat st;
        while (ncand < 64 && vfs_readdir("C:\\PetraOS\\system", &cookie, &st) > 0) {
            if (pfx_len == 0 || kstrnicmp(st.name, pfx, pfx_len) == 0) {
                int dup = 0;
                for (int j = 0; j < ncand; j++) {
                    if (kstricmp(s_cands[j], st.name) == 0) {
                        dup = 1;
                        break;
                    }
                }

                if (!dup) {
                    kstrlcpy(s_cands[ncand], st.name, sizeof s_cands[ncand]);
                    s_is_dir[ncand++] = 0;
                }
            }
        }
    }

    if (ncand == 0) {
        return 0;
    }

    /* Compute case-insensitive longest common prefix among matches. */
    usize lcp = kstrlen(s_cands[0]);
    for (int i = 1; i < ncand; i++) {
        usize j = 0;
        while (j < lcp && s_cands[i][j]) {
            char a = s_cands[0][j], b = s_cands[i][j];
            if (a >= 'A' && a <= 'Z') {
                a = (char)(a - 'A' + 'a');
            }

            if (b >= 'A' && b <= 'Z') {
                b = (char)(b - 'A' + 'a');
            }

            if (a != b) {
                break;
            }

            j++;
        }
        lcp = j;
    }

    if (ncand > 1 && lcp <= pfx_len) {
        /* Already at longest common prefix: show matches cleanly and re-print prompt! */
        con_putc('\n');
        int show = ncand < 32 ? ncand : 32;
        for (int i = 0; i < show; i++) {
            con_set_attr(s_is_dir[i] ? 0x0B : 0x07);
            con_puts("  ");
            con_puts(s_cands[i]);

            if (s_is_dir[i]) {
                con_putc('\\');
            }

            if ((i & 3) == 3 || i + 1 == show) {
                con_putc('\n');
            }
        }

        if (ncand > show) {
            kprintf("  ... (%d more)\n", ncand - show);
        }

        shell_prompt();
        *listed = 1;
        return 1;
    }

    /* Build replacement text for buf[start..pos). */
    usize r = 0;

    int need_q = tok_quoted;
    if (!need_q) {
        for (usize i = 0; s_dir_part[i]; i++) {
            if (s_dir_part[i] == ' ') {
                need_q = 1;
            }
        }
        for (usize i = 0; i < lcp; i++) {
            if (s_cands[0][i] == ' ') {
                need_q = 1;
            }
        }
    }

    if (need_q && r + 1 < sizeof s_rep) {
        s_rep[r++] = '"';
    }

    for (usize i = 0; s_dir_part[i] && r + 1 < sizeof s_rep; i++) {
        s_rep[r++] = s_dir_part[i];
    }
    for (usize i = 0; i < lcp && r + 1 < sizeof s_rep; i++) {
        s_rep[r++] = s_cands[0][i];
    }

    if (ncand == 1) {
        if (s_is_dir[0]) {
            if (r + 1 < sizeof s_rep) {
                s_rep[r++] = '\\';
            }
        } else {
            if (need_q && r + 1 < sizeof s_rep) {
                s_rep[r++] = '"';
            }

            if (pos == n && r + 1 < sizeof s_rep) {
                s_rep[r++] = ' ';
            }
        }
    }

    s_rep[r] = 0;

    usize tail = n - pos;
    if (start + r + tail >= cap) {
        return 0;
    }

    memmove(buf + start + r, buf + pos, tail);
    memcpy(buf + start, s_rep, r);
    *len = start + r + tail;
    *cur = start + r;
    buf[*len] = 0;
    return 1;
}

/* The buffers of tab_complete are static and shared by the shells of all
   terminals; vfs_readdir may block, so one completion runs at a time. */
static int shell_tab_complete(char *buf, usize cap, usize *len, usize *cur, int *listed)
{
    static KMutex lock;
    kmutex_lock(&lock);
    int r = tab_complete(buf, cap, len, cur, listed);
    kmutex_unlock(&lock);
    return r;
}

static void cmd_kill(const char *args)
{
    char tok[64];
    const char *p = next_arg(args, tok, sizeof tok);

    if (!tok[0]) {
        kprintf("usage: kill <pid | name> [...]\n");
        return;
    }

    while (tok[0]) {
        int all_digits = 1;
        u64 pid64 = 0;
        for (const char *c = tok; *c; c++) {
            if (*c < '0' || *c > '9') {
                all_digits = 0;
                break;
            }

            pid64 = pid64 * 10u + (u64)(*c - '0');
            if (pid64 > 0xFFFFFFFFull) {
                all_digits = 0;
                break;
            }
        }

        if (all_digits && pid64 > 0) {
            Process *proc = proc_by_pid((u32)pid64);
            if (proc && proc->state != P_EXITED) {
                kprintf("kill: terminating %s (pid %u)\n", proc->name, proc->pid);
                proc_kill(proc, STATUS_CONTROL_C_EXIT);
            } else {
                kprintf("kill: no running process with pid %u\n", (u32)pid64);
            }
        } else {
            char with_exe[72];
            ksnprintf(with_exe, sizeof with_exe, "%s.exe", tok);
            int hits = 0;
            for (int i = 0; i < MAX_PROCS; i++) {
                Process *proc = g_procs[i];
                if (!proc || proc->state == P_EXITED) {
                    continue;
                }

                if (kstricmp(proc->name, tok) == 0 || kstricmp(proc->name, with_exe) == 0) {
                    kprintf("kill: terminating %s (pid %u)\n", proc->name, proc->pid);
                    proc_kill(proc, STATUS_CONTROL_C_EXIT);
                    hits++;
                }
            }

            if (!hits) {
                kprintf("kill: no running process matching '%s'\n", tok);
            }
        }

        p = next_arg(p, tok, sizeof tok);
    }
}

static void cmd_term(const char *args)
{
    char tok[16];
    next_arg(args, tok, sizeof tok);

    if (!tok[0]) {
        con_list();
        return;
    }

    int n = 0;
    for (const char *c = tok; *c >= '0' && *c <= '9' && n < 1000; c++) {
        n = n * 10 + (*c - '0');
    }

    if (n < 1 || !con_dump(n - 1)) {
        kprintf("term: there is no terminal %s\n", tok);
    }
}

/* The "gpu" commands that only read the card ("vbios save" also writes the copy to C:). Every
   other one may change clocks, voltages, power limits or the state of the driver
   (docs/RULES.md 3.2). A new "gpu" command is refused for remote clients until it is added here. */
static int gpu_cmd_reads_only(const char *a)
{
    static const char *const ok[] = {"",           "info",  "disp",      "clocks",
                                     "clocks raw", "vbios", "vbios save"};
    char arg[32];
    usize n = kstrlen(a);
    while (n > 0 && (a[n - 1] == ' ' || a[n - 1] == '\t')) {
        n--;
    }

    if (n >= sizeof arg) {
        return 0;
    }

    memcpy(arg, a, n);
    arg[n] = 0;
    for (usize i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        if (kstricmp(arg, ok[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static int shell_path_is_protected_full(const char *full, int protect_petraos_root)
{
    if (!full || full[0] != 'C' || full[1] != ':' || full[2] != '\\') {
        return 0;
    }

    if (kstrnicmp(full + 3, "PetraOS\\system", 14) == 0 && (full[17] == 0 || full[17] == '\\')) {
        return 1;
    }

    if (kstrnicmp(full + 3, "PetraOS\\kexec", 13) == 0 && (full[16] == 0 || full[16] == '\\')) {
        return 1;
    }

    if (kstrnicmp(full + 3, "PetraOS\\dev.key", 15) == 0 && (full[18] == 0 || full[18] == '\\')) {
        return 1;
    }

    if (kstricmp(full + 3, "PetraOS\\config\\privacy.cfg") == 0 ||
        kstricmp(full + 3, "PetraOS\\config\\ntfs.cfg") == 0 ||
        kstricmp(full + 3, "PetraOS\\config\\.__ntfs_tmp.cfg") == 0 ||
        kstricmp(full + 3, "PetraOS\\config\\ai.cfg") == 0 || kstricmp(full + 3, "ai.cfg") == 0) {
        return 1;
    }

    if (kstricmp(full + 3, ".__dev_tmp.bin") == 0) {
        return 1;
    }

    if (protect_petraos_root &&
        (kstricmp(full + 3, "PetraOS") == 0 || kstricmp(full + 3, "PetraOS\\config") == 0)) {
        return 1;
    }

    usize flen = kstrlen(full);
    if (flen >= 7 && kstricmp(full + flen - 4, ".efi") == 0) {
        return 1;
    }

    return 0;
}

static int shell_path_is_read_protected_full(const char *full)
{
    if (!full || !*full) {
        return 0;
    }

    if (privacy_is_path(full)) {
        return 1;
    }

    if (full[0] == 'C' && full[1] == ':' && full[2] == '\\') {
        if (kstrnicmp(full + 3, "PetraOS\\dev.key", 15) == 0 &&
            (full[18] == 0 || full[18] == '\\')) {
            return 1;
        }

        if (kstricmp(full + 3, "PetraOS\\config\\ai.cfg") == 0 ||
            kstricmp(full + 3, "ai.cfg") == 0) {
            return 1;
        }
    }

    return 0;
}

static int shell_path_is_protected(const char *arg, int protect_petraos_root)
{
    char full[VFS_PATH];

    if (!arg || !*arg || !vfs_full(arg, full)) {
        return 0;
    }

    return shell_path_is_protected_full(full, protect_petraos_root);
}

static const char *shell_reject_protected_fs(const char *p, int menu)
{
    const char *a;
    char p1[VFS_PATH], p2[VFS_PATH];

    if ((a = match(p, "del")) != NULL || (a = match(p, "rmdir")) != NULL ||
        (a = match(p, "rd")) != NULL) {
        next_arg(a, p1, sizeof p1);

        if (shell_path_is_protected(p1, 1)) {
            return menu ? "menu scripts cannot modify C:\\PetraOS\\system, kexec, dev.key, or .efi "
                          "files"
                        : "modifying C:\\PetraOS\\system, kexec, dev.key, or .efi files requires "
                          "'dev on --allow-hw'";
        }
    } else if ((a = match(p, "mkdir")) != NULL || (a = match(p, "md")) != NULL) {
        next_arg(a, p1, sizeof p1);

        if (shell_path_is_protected(p1, 0)) {
            return menu ? "menu scripts cannot create directories under C:\\PetraOS\\system, "
                          "kexec, or dev.key"
                        : "modifying C:\\PetraOS\\system, kexec, or dev.key requires 'dev on "
                          "--allow-hw'";
        }
    } else if ((a = match(p, "copy")) != NULL) {
        a = next_arg(a, p1, sizeof p1);
        next_arg(a, p2, sizeof p2);

        if (shell_path_is_protected(p2, 1)) {
            return menu ? "menu scripts cannot copy into C:\\PetraOS\\system, kexec, dev.key, or "
                          ".efi files"
                        : "copying into C:\\PetraOS\\system, kexec, dev.key, or .efi files "
                          "requires 'dev on --allow-hw'";
        }
    } else if ((a = match(p, "ren")) != NULL || (a = match(p, "move")) != NULL) {
        a = next_arg(a, p1, sizeof p1);
        next_arg(a, p2, sizeof p2);

        if (shell_path_is_protected(p1, 1) || shell_path_is_protected(p2, 1)) {
            return menu ? "menu scripts cannot move/rename C:\\PetraOS\\system, kexec, dev.key, or "
                          ".efi files"
                        : "moving/renaming C:\\PetraOS\\system, kexec, dev.key, or .efi files "
                          "requires 'dev on --allow-hw'";
        }
    } else if ((a = match(p, "dmesg")) != NULL) {
        a = next_arg(a, p1, sizeof p1);

        if (kstricmp(p1, "save") == 0) {
            if (menu) {
                return "'dmesg save' is blocked in menu scripts";
            }

            next_arg(a, p1, sizeof p1);

            if (p1[0] && shell_path_is_protected(p1, 1)) {
                return "writing to C:\\PetraOS\\system, kexec, dev.key, or .efi files requires "
                       "'dev on --allow-hw'";
            }
        }
    } else if ((a = match(p, "screenshot")) != NULL || (a = match(p, "shot")) != NULL) {
        if (menu) {
            return "'screenshot' is blocked in menu scripts";
        }

        next_arg(a, p1, sizeof p1);

        if (p1[0] && shell_path_is_protected(p1, 1)) {
            return "writing to C:\\PetraOS\\system, kexec, dev.key, or .efi files requires 'dev on "
                   "--allow-hw'";
        }
    }

    return NULL;
}

/* 1 if `p` starts with a kernel-shell built-in command name (matches shell_exec). */
static int shell_is_builtin_cmd(const char *p)
{
    static const char *const builtins[] = {
        "help",     "?",      "echo",     "dir",    "ls",      "cd",         "del",    "mkdir",
        "md",       "rmdir",  "rd",       "copy",   "ren",     "move",       "disk",   "lspci",
        "usb",      "audio",  "gpu",      "nvgpu",  "diag",    "mem",        "net",    "wifi",
        "wifitest", "ping",   "nslookup", "dmesg",  "stubs",   "limits",     "perf",   "dev",
        "reload",   "kexec",  "format",   "mmtest", "gputest", "nvtest",     "cls",    "clear",
        "ver",      "uptime", "ps",       "kill",   "wm",      "screenshot", "shot",   "cpus",
        "term",     "reboot", "shutdown", "peinfo", "run",     "privacy",    "uitree", "agent",
        "diagapp",  "tx"};
    for (usize i = 0; i < sizeof builtins / sizeof builtins[0]; i++) {
        if (match(p, builtins[i]) != NULL) {
            return 1;
        }
    }
    return 0;
}

/* The policy for a shell line from a restricted source (dev.h):
   local = 0: Dev Mode EXEC
   local = 1: local console line typed after injected input
   local = 2: menu script launched from apps.cfg (allowlist only, always restricted)
   local = 4: disk script launched from a local console (no reload/kexec/dev/format). */
const char *shell_remote_reject(const char *line, int local)
{
    const char *p = skip_spaces(line), *a;
    int menu = (local == 2);

    if (local == 4) {
        if (match(p, "dev")) {
            return "'dev' is blocked inside disk scripts";
        }

        if (match(p, "reload") || match(p, "kexec")) {
            return "'reload'/'kexec' is blocked inside disk scripts";
        }

        if (match(p, "format")) {
            return "'format' is blocked inside disk scripts";
        }

        if (match(p, "kill")) {
            return "'kill' is blocked inside disk scripts";
        }

        if (match(p, "privacy")) {
            return "'privacy' is blocked inside disk scripts";
        }

        if (match(p, "agent")) {
            return "'agent' is blocked inside disk scripts";
        }

        if ((a = match(p, "tx")) != NULL) {
            char sub[32];
            next_arg(a, sub, sizeof sub);

            if (kstricmp(sub, "commit") == 0) {
                return "'tx commit' is blocked inside disk scripts";
            }
        }

        return shell_reject_protected_fs(p, 0);
    }

    if ((a = match(p, "dev")) != NULL) {
        if (local == 1 && (match(a, "off") || match(a, "status") || !*a)) {
            return NULL;
        }

        if (menu) {
            return "'dev' is blocked in menu scripts";
        }

        return local ? "'dev' after remote input: only 'dev off' and 'dev status' (type the line "
                       "again yourself)"
                     : "dev/reload command cannot be invoked via EXEC (use DEV_OP_RELOAD)";
    }

    if (match(p, "reload") || match(p, "kexec")) {
        if (menu) {
            return "'reload'/'kexec' is blocked in menu scripts";
        }

        return local ? "'reload' after remote input (type the line again yourself)"
                     : "dev/reload command cannot be invoked via EXEC (use DEV_OP_RELOAD)";
    }

    if (match(p, "format")) {
        return menu ? "'format' is blocked in menu scripts"
                    : "'format' is blocked via remote shell";
    }

    if ((a = match(p, "agent")) != NULL && !dev_allow_hw()) {
        char s1[32], s2[32];
        const char *rest = next_arg(a, s1, sizeof s1);
        next_arg(rest, s2, sizeof s2);

        if (!(kstricmp(s1, "ui") == 0 &&
              (s2[0] == 0 || kstricmp(s2, "status") == 0 || kstricmp(s2, "off") == 0))) {
            return "'agent ui on' requires local console or 'dev on --allow-hw'";
        }
    }

    if ((a = match(p, "tx")) != NULL && !dev_allow_hw()) {
        char sub[32];
        next_arg(a, sub, sizeof sub);

        if (kstricmp(sub, "commit") == 0) {
            return "'tx commit' requires local approval or 'dev on --allow-hw'";
        }
    }

    if (menu) {
        /* SEC-4 / CFG-9: strict allowlist for menu scripts. Only launching programs/scripts
           and benign read-only/navigation built-ins are allowed; everything else (including
           screenshot, dmesg, copy/del/ren/mkdir, gpu/wm/audio/net/reboot/dev/reload) is refused. */
        if (p[0] && p[1] == ':' && !p[2]) {
            return NULL;
        }

        if (match(p, "echo") || match(p, "cd") || match(p, "dir") || match(p, "ls") ||
            match(p, "help") || match(p, "?") || match(p, "ver") || match(p, "uptime") ||
            match(p, "cls") || match(p, "clear") || match(p, "run")) {
            return NULL;
        }

        if (shell_is_builtin_cmd(p)) {
            return "this built-in command is blocked in menu scripts";
        }

        return NULL;
    }

    if (local == 1 && (a = match(p, "privacy")) != NULL && *a) {
        return "mutating 'privacy' commands after injected input are blocked (type the line "
               "yourself)";
    }

    if (dev_allow_hw()) {
        return NULL;
    }

    if (match(p, "reboot") || match(p, "shutdown")) {
        return "reboot/shutdown blocked without 'dev on --allow-hw'";
    }

    if (match(p, "kill")) {
        return "'kill' requires local console or 'dev on --allow-hw'";
    }

    if ((a = match(p, "privacy")) != NULL && *a) {
        return "mutating 'privacy' commands require local console or 'dev on --allow-hw'";
    }

    if ((a = match(p, "gpu")) != NULL && !gpu_cmd_reads_only(a)) {
        return "this gpu command is blocked without 'dev on --allow-hw' (allowed: info, disp, "
               "clocks [raw], vbios [save])";
    }

    if ((a = match(p, "nvgpu")) != NULL && !nvgpu_cmd_reads_only(a)) {
        return "this nvgpu command is blocked without 'dev on --allow-hw' (allowed: info, gsp, "
               "mem, disp, regs)";
    }

    if ((a = match(p, "wifi")) != NULL && !wifi_cmd_reads_only(a)) {
        return "this wifi command is blocked without 'dev on --allow-hw' (allowed: status, info, "
               "list, diag)";
    }

    if (match(p, "wifitest")) {
        return "'wifitest' is blocked without 'dev on --allow-hw'";
    }

    if (match(p, "gputest") || match(p, "nvtest")) {
        return "GPU selftest is blocked without 'dev on --allow-hw'";
    }

    if ((a = match(p, "wm")) != NULL && (kstricmp(a, "gpu on") == 0 || kstricmp(a, "on") == 0)) {
        return "'wm gpu on' is blocked without 'dev on --allow-hw'";
    }

    if ((a = match(p, "audio")) != NULL && *a) {
        return "mutating 'audio' commands are blocked without 'dev on --allow-hw' (only bare "
               "'audio' status is allowed)";
    }

    return shell_reject_protected_fs(p, 0);
}

static void shell_exec(char *line, int depth)
{
    const char *a;
    usize len = kstrlen(line);
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) {
        line[--len] = 0;
    }

    int bg = len > 0 && line[len - 1] == '&'; /* "prog args &": do not wait for it */
    if (bg) {
        line[--len] = 0;
    }

    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) {
        line[--len] = 0;
    }

    const char *p = skip_spaces(line);
    if (!*p) {
        return;
    }

    int con = con_current_id();
    if (s_remote[con]) { /* also every line of a script: run_script comes back here */
        int mode = s_remote[con] == 4 ? 4 : (s_remote[con] == 2 ? 2 : (s_remote[con] == 3 ? 1 : 0));

        const char *why = shell_remote_reject(p, mode);
        if (why) {
            kprintf("dev: blocked: %s\n", why);
            s_blocked[con] = 1;
            s_last_exit[con] = DEV_EXIT_BLOCKED;
            return;
        }
    }

    if (match(p, "help") || match(p, "?")) {
        cmd_help();
    } else if ((a = match(p, "echo")) != NULL) {
        kprintf("%s\n", a);
    } else if ((a = match(p, "dir")) != NULL || (a = match(p, "ls")) != NULL) {
        cmd_dir(a);
    } else if ((a = match(p, "cd")) != NULL) {
        cmd_cd(a);
    } else if (p[0] && p[1] == ':' && !p[2]) {
        cmd_cd(p); /* "C:" / "W:" / "X:" */
    } else if ((a = match(p, "del")) != NULL) {
        cmd_path("del", a, 0);
    } else if ((a = match(p, "mkdir")) != NULL || (a = match(p, "md")) != NULL) {
        cmd_path("mkdir", a, 1);
    } else if ((a = match(p, "rmdir")) != NULL || (a = match(p, "rd")) != NULL) {
        cmd_path("rmdir", a, 2);
    } else if ((a = match(p, "copy")) != NULL) {
        cmd_two("copy", a, 1);
    } else if ((a = match(p, "ren")) != NULL || (a = match(p, "move")) != NULL) {
        cmd_two("ren", a, 0);
    } else if (match(p, "disk")) {
        cmd_disk();
    } else if (match(p, "bootstate")) {
        cmd_bootstate();
    } else if ((a = match(p, "lspci")) != NULL) {
        if (kstricmp(a, "-v") == 0) {
            pci_list_verbose();
        } else if (kstricmp(a, "-i") == 0) {
            pci_list_irq();
        } else {
            pci_list();
        }
    } else if (match(p, "usb")) {
        xhci_list();
    } else if ((a = match(p, "audio")) != NULL) {
        audio_cmd(a);
    } else if ((a = match(p, "gpu")) != NULL) {
        const char *sub = kskip_spaces(a);

        if (kstrnicmp(sub, "mode", 4) == 0 && (sub[4] == 0 || sub[4] == ' ')) {
            cmd_gpu_mode(kskip_spaces(sub + 4));
        } else if (kstrnicmp(sub, "hz", 2) == 0 && (sub[2] == 0 || sub[2] == ' ')) {
            cmd_gpu_hz(kskip_spaces(sub + 2));
        } else {
            amdgpu_cmd(a);
        }
    } else if ((a = match(p, "nvgpu")) != NULL) {
        nvgpu_cmd(a);
    } else if (match(p, "diag")) {
        diag_cmd();
    } else if (match(p, "mem")) {
        cmd_mem();
    } else if ((a = match(p, "net")) != NULL) {
        cmd_net(a);
    } else if ((a = match(p, "wifi")) != NULL) {
        wifi_cmd(a);
    } else if (match(p, "wifitest")) {
        wifi_selftest();
    } else if ((a = match(p, "ping")) != NULL) {
        cmd_ping(a);
    } else if ((a = match(p, "nslookup")) != NULL) {
        cmd_nslookup(a);
    } else if ((a = match(p, "dmesg")) != NULL) {
        cmd_dmesg(a);
    } else if (match(p, "stubs")) {
        win32_dump_stubs();
    } else if (match(p, "limits")) {
        limits_print();
    } else if ((a = match(p, "perf")) != NULL) {
        perf_cmd(a);
    } else if ((a = match(p, "dev")) != NULL) {
        dev_cmd(a);
    } else if ((a = match(p, "privacy")) != NULL) {
        privacy_cmd(a);
    } else if (match(p, "uitree")) {
        ui_tree_dump_cmd();
    } else if ((a = match(p, "agent")) != NULL) {
        ui_agent_cmd(a);
    } else if ((a = match(p, "diagapp")) != NULL) {
        proc_diag_cmd(a);
    } else if ((a = match(p, "tx")) != NULL) {
        tx_cmd(a);
    } else if ((a = match(p, "reload")) != NULL) {
        kexec_cmd(a);
    } else if (match(p, "mmtest")) {
        mm_selftest();
    } else if (match(p, "gputest")) {
        int gpu_ok = amdgpu_selftest();
        int revert_ok = wm_selftest_display_revert();

        if (!revert_ok) {
            kprintf("gputest: wm_selftest_display_revert FAIL\n");
        }

        (void)gpu_ok;
    } else if (match(p, "nvtest")) {
        nvgpu_selftest();
    } else if (match(p, "cls") || match(p, "clear")) {
        con_clear();
    } else if (match(p, "ver")) {
        kprintf("PetraOS " PETRA_VERSION
                " (Build %s, %s) -- minimalist x86-64 OS for Windows PE32+ programs\n",
                g_petra_build, g_petra_build_date);
    } else if (match(p, "uptime")) {
        kprintf("  %llu.%03llu s\n", g_ticks / HZ, g_ticks % HZ * 1000 / HZ);
    } else if ((a = match(p, "ps")) != NULL) {
        proc_list_ex(kstricmp(a, "-t") == 0);
    } else if ((a = match(p, "kill")) != NULL) {
        cmd_kill(a);
    } else if ((a = match(p, "wm")) != NULL) {
        if (*a) {
            wm_gpu_cmd(a);
        } else {
            wm_stats();
        }
    } else if ((a = match(p, "screenshot")) != NULL || (a = match(p, "shot")) != NULL) {
        cmd_screenshot(a);
    } else if (match(p, "cpus")) {
        cpu_list();
    } else if ((a = match(p, "term")) != NULL) {
        cmd_term(a);
    } else if (match(p, "reboot")) {
        cmd_reboot();
    } else if (match(p, "shutdown")) {
        cmd_shutdown();
    } else if ((a = match(p, "peinfo")) != NULL) {
        if (*a) {
            img_begin();
            pe_dump(a);
            img_end();
        } else {
            kprintf("usage: peinfo <file>\n");
        }
    } else if ((a = match(p, "run")) != NULL) {
        run_program(a, 0, bg, depth);
    } else {
        run_program(p, 1, bg, depth);
    }
}

u32 shell_exec_dev(const char *line)
{
    char buf[512];
    kstrlcpy(buf, line, sizeof buf);
    int id = con_current_id();
    s_last_exit[id] = 0;
    s_blocked[id] = 0;
    s_remote[id] = 1;
    shell_exec(buf, 0);
    s_remote[id] = 0;
    return s_blocked[id] ? DEV_EXIT_BLOCKED : s_last_exit[id];
}

/* Read and run commands until the terminal of the caller's console closes. */
static void shell_loop(void)
{
    char line[512];
    int id = con_current_id();
    u32 seen = dev_inject_seq();
    while (!input_hung_up(id)) {
        shell_prompt();
        input_clear_interrupt();
        i64 len = input_readline(line, sizeof line);
        /* Input injected by a Dev Mode client since the line before this one was entered (that
           includes keys typed ahead while a command ran) may have written this line or pressed
           its Enter: it runs under the policy for remote commands. */
        u32 now = dev_inject_seq();
        int injected = now != seen;
        seen = now;

        if (input_hung_up(id)) {
            break;
        }

        if (len < 0) {
            kprintf("^C\n");
            continue;
        }

        s_remote[id] = injected ? 3 : 0;
        shell_exec(line, 0);
        s_remote[id] = 0;
    }
}

/* The shell of console 0, which never closes; it also starts the drivers. */
static void shell(void *arg)
{
    (void)arg;
    net_init();   /* the stack and its "net" thread, then the devices */
    e1000_init(); /* sleeps during controller reset: not on the boot thread */
    alc_init();   /* Qualcomm Atheros AR816x/AR817x / Killer E2x00 Ethernet */
    audio_init(); /* kernel audio mixer + Intel HDA */
    xhci_init();  /* enumerate USB HID + USB Mass Storage + USB Audio */
    disk_init();  /* NVMe -> AHCI SATA -> USB MSC */

    if (fs_mounted()) {
        vfs_chdir("C:\\");
        win32_env_reload_cfg(); /* load C:\PetraOS\config\env.cfg + C:\Home\.petra\env.cfg */
        privacy_reload_cfg();   /* load C:\PetraOS\config\privacy.cfg */

        if (privacy_mount_windows()) {
            ntfs_init(); /* only mount W: at boot when explicitly saved as Always */
        }

        audio_load_config(); /* restore saved C:\PetraOS\config\audio.cfg */
    }

    dev_resume_kexec(); /* re-arm Dev Mode before heavy GPU/Wi-Fi boot init */

    if (fs_mounted()) {
        gpudev_boot_init(); /* auto-init supported GPUs once C: and Dev Mode are ready */
        wifi_boot_init();   /* probe Wi-Fi adapters and auto-connect saved profile */
    }

    if (g_installer_mode && g_gui && ram_find("installer.exe")) {
        struct Process *ip = proc_spawn("C:\\PetraOS\\system\\installer.exe", "installer.exe");
        if (ip) {
            proc_detach(ip);
        } else {
            kprintf("PetraOS: failed to start C:\\PetraOS\\system\\installer.exe\n");
        }
    }

    boot_confirm_kick();
    input_set_tab_cb(shell_tab_complete);
    shell_loop();
}

/* The shell of a further terminal (its thread's con is the console id). */
static void shell_term(void *arg)
{
    int id = (int)(usize)arg;
    vfs_chdir("C:\\");
    con_set_attr(0x0B);
    kprintf("PetraOS " PETRA_VERSION);
    con_set_attr(0x07);
    kprintf(" - terminal %d. Type 'help'.\n\n", id + 1);
    shell_loop();
    proc_console_close(id, 1);
    con_close(id);
}

int shell_open(int id)
{
    char name[16];
    ksnprintf(name, sizeof name, "shell%d", id + 1);

    Thread *t = thread_create_ex(name, shell_term, (void *)(usize)id, NULL, as_kernel(), 0, 1);
    if (!t) {
        return 0;
    }

    t->con = id;
    sched_resume(t);
    return 1;
}

void kmain(void)
{
    volatile u64 keep_kexec_hdr = g_kexec_hdr.magic0;
    (void)keep_kexec_hdr;
    serial_init();
    kprintf("\nPetraOS: kernel at %p, %u boot files\n", (void *)g_boot.kernel_base, g_boot.nfiles);

    g_installer_mode = (ram_find("PETRA_INSTALL") != NULL);
    if (g_installer_mode) {
        kprintf("PetraOS: installer mode (PETRA_INSTALL marker present)\n");
    }

    cpu_init();
    mm_init();
    irq_init();
    pci_init();
    con_init();
    csprng_init();
    sched_init();
    input_init();

    con_clear();
    con_set_attr(0x0B);
    kprintf("PetraOS " PETRA_VERSION " (Build %s)", g_petra_build);
    con_set_attr(0x07);
    kprintf(" - a minimalist OS that runs Windows PE32+ executables\n");
    kprintf("%ux%u framebuffer, %llu MB RAM free, %u files on disk. Type 'help'.\n\n",
            g_boot.fb_width, g_boot.fb_height, mm_free_pages() * 4 / 1024, g_boot.nfiles);
    smp_init();
    gui_init();

    if (!thread_create("shell", shell, NULL, NULL, as_kernel(), 0)) {
        panic("cannot start the shell");
    }

    /* This is now the idle thread: it runs when nothing else can, and is
       the only place where the kernel waits with interrupts enabled. */
    for (;;) {
        sched_yield();
        cpu_idle();
    }
}

/* files_fs.c -- the file manager: folders, sorting, history, copying and moving.
 */
#define MINI_PART
#include "files_int.h"

#define MAX_HIST 32

HWND g_hwnd;

char g_dir[300];
PlaceInfo g_places[MAX_PLACES];
int g_nplaces;

static char g_hist[MAX_HIST][300];
int g_hist_len, g_hist_pos = -1;

Entry g_entries[MAX_ENTRIES];
int g_nentries;
short g_vis_idx[MAX_ENTRIES];
int g_nvis, g_ndirs, g_nfiles;
U64 g_total_bytes, g_disk_free, g_disk_total;
int g_has_disk_info;

int g_sort_col = SORT_NAME, g_sort_desc = 0;

/* Preview state (text/hex + decoded image thumbnail) */
int g_prev_entry = -2;
BYTE g_prev_buf[PREVIEW_CAP];
DWORD g_prev_len;
int g_prev_binary, g_prev_err, g_prev_scroll;
int g_prev_dir_dirs, g_prev_dir_files, g_prev_dir_capped;

char g_status_msg[128];

/* Internal multi-item file clipboard */
char g_clip_dir[300], g_clip_names[MAX_ENTRIES][260];
BYTE g_clip_is_dir[MAX_ENTRIES];
int g_clip_count, g_clip_cut;

int is_clip_cut_name(const char *name)
{
    if (!g_clip_cut || g_clip_count <= 0 || sicmp(g_dir, g_clip_dir) != 0) {
        return 0;
    }

    for (int i = 0; i < g_clip_count; i++) {
        if (sicmp(g_clip_names[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* --------------------------------------------------------------- helpers */

static int ext_in(const char *ext, const char *const *list, int n)
{
    for (int i = 0; ext && i < n; i++) {
        if (sicmp(ext, list[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

int file_kind(const char *name, int is_dir)
{
    static const char *const img[] = {"png", "jpg", "jpeg", "jpe", "jfif",
                                      "bmp", "dib", "gif",  "ppm", "pgm"};
    static const char *const code[] = {"txt", "c",   "h",    "cpp", "hpp", "md",  "py",
                                       "cmd", "bat", "json", "log", "asm", "ini", "cfg"};
    static const char *const bin[] = {"bin", "img", "gguf", "obj", "lib", "a", "o", "iso"};
    static const char *const exe[] = {"exe", "dll", "efi"};

    if (is_dir) {
        return FK_DIR;
    }

    const char *ext = file_ext(name);
    if (!ext) {
        return FK_OTHER;
    }

    if (ext_in(ext, exe, 3)) {
        return FK_EXE;
    }

    if (ext_in(ext, img, 10)) {
        return FK_IMG;
    }

    if (ext_in(ext, code, 14)) {
        return FK_CODE;
    }

    if (ext_in(ext, bin, 8)) {
        return FK_BIN;
    }

    return FK_OTHER;
}

static int str_contains_ci(const char *hay, const char *needle)
{
    if (!needle[0]) {
        return 1;
    }

    for (const char *h = hay; *h; h++) {
        const char *a = h, *b = needle;
        while (*a && *b && ch_up(*a) == ch_up(*b)) {
            a++;
            b++;
        }

        if (!*b) {
            return 1;
        }
    }
    return 0;
}

void entry_type_label(const Entry *e, char *out)
{
    if (e->is_dir) {
        scpy(out, "Folder", 16);
        return;
    }

    const char *ext = file_ext(e->name);
    if (!ext || !ext[0]) {
        scpy(out, "File", 16);
        return;
    }

    int i = 0;
    while (ext[i] && i < 6) {
        out[i] = ch_up(ext[i]);
        i++;
    }
    out[i] = 0;
}

void parent_dir(const char *dir, char *out, int cap, char *child_out, int child_cap)
{
    char tmp[300];
    scpy(tmp, dir, sizeof tmp);
    int len = mlen(tmp);
    while (len > 3 && tmp[len - 1] == '\\') {
        tmp[--len] = 0;
    }
    int cut = len;
    while (cut > 3 && tmp[cut - 1] != '\\') {
        cut--;
    }

    if (child_out) {
        scpy(child_out, tmp + cut, child_cap);
    }

    if (cut <= 3) {
        tmp[3] = 0;
    } else {
        tmp[cut - 1] = 0;
    }

    scpy(out, tmp, cap);
}

/* ------------------------------------------------------------- filesystem */

typedef ULONGLONG(WINAPI *FnPetraNtfsStatus)(void);
typedef ULONGLONG(WINAPI *FnPetraNtfsPromptMount)(void);

static FnPetraNtfsStatus g_fn_ntfs_status;
static FnPetraNtfsPromptMount g_fn_ntfs_prompt;
static int g_ntfs_api_init;
unsigned int g_ntfs_status;

static void init_ntfs_api(void)
{
    if (g_ntfs_api_init) {
        return;
    }

    g_ntfs_api_init = 1;

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        g_fn_ntfs_status = (FnPetraNtfsStatus)GetProcAddress(k32, "PetraNtfsStatus");
        g_fn_ntfs_prompt = (FnPetraNtfsPromptMount)GetProcAddress(k32, "PetraNtfsPromptMount");
    }
}

void mount_windows_drive(void)
{
    init_ntfs_api();

    if (!g_fn_ntfs_prompt) {
        return;
    }

    ULONGLONG res = g_fn_ntfs_prompt();
    if (res == PETRA_NTFS_PROMPT_MOUNTED || res == PETRA_NTFS_PROMPT_SAVE_FAILED) {
        refresh_dir_ex(NULL, 0);
        scpy(g_dir, "W:\\", sizeof g_dir);
        refresh_dir_ex(NULL, 1);

        if (res == PETRA_NTFS_PROMPT_SAVE_FAILED) {
            scpy(g_status_msg, "Mounted for this session (could not save Always setting)",
                 sizeof g_status_msg);
            inv_all();
        }
    } else if (res == PETRA_NTFS_PROMPT_NOT_FOUND) {
        refresh_dir_ex(NULL, 0);
        scpy(g_status_msg, "No NTFS (Windows) drive found", sizeof g_status_msg);
        inv_all();
    } else if (res == PETRA_NTFS_PROMPT_DENIED) {
        scpy(g_status_msg, "Use the mouse or keyboard directly to turn on Windows drive",
             sizeof g_status_msg);
        inv_all();
    } else {
        g_ntfs_status = g_fn_ntfs_status ? (unsigned int)g_fn_ntfs_status() : 0u;
        inv_all();
    }
}

static void refresh_drives_and_places(void)
{
    init_ntfs_api();
    g_ntfs_status = g_fn_ntfs_status ? (unsigned int)g_fn_ntfs_status() : 0u;
    DWORD mask = GetLogicalDrives();
    g_ndrives = 0;
    for (int i = 0; i < 26 && g_ndrives < MAX_DRIVES; i++) {
        if (!(mask & (1u << i))) {
            continue;
        }

        DriveInfo *d = &g_drives[g_ndrives++];
        d->letter = (char)('A' + i);
        char root[4] = {d->letter, ':', '\\', 0};
        ULARGE_INTEGER av, tot, fr;
        d->has_space = GetDiskFreeSpaceExA(root, &av, &tot, &fr) != 0 && tot.QuadPart > 0;
        d->freeb = d->has_space ? av.QuadPart : 0;
        d->total = d->has_space ? tot.QuadPart : 0;
    }

    if (!g_ndrives) {
        g_drives[0].letter = 'C';
        g_drives[0].has_space = 0;
        g_ndrives = 1;
    }

    static const struct {
        const char *lbl;
        const char *path;
    } cands[] = {
        {"Home", "C:\\Home"},
        {"Desktop", "C:\\Home\\Desktop"},
        {"Documents", "C:\\Home\\Documents"},
        {"Downloads", "C:\\Home\\Downloads"},
        {"Pictures", "C:\\Home\\Pictures"},
        {"Screenshots", "C:\\screenshots"},
        {"Apps", "C:\\Apps"},
        {"Bin", "C:\\bin"},
        {"Images", "C:\\img"},
    };
    g_nplaces = 0;
    for (int i = 0; i < (int)(sizeof(cands) / sizeof(cands[0])) && g_nplaces < MAX_PLACES; i++) {
        DWORD attr = GetFileAttributesA(cands[i].path);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            scpy(g_places[g_nplaces].label, cands[i].lbl, sizeof g_places[0].label);
            scpy(g_places[g_nplaces].path, cands[i].path, sizeof g_places[0].path);
            g_nplaces++;
        }
    }
}

static int entry_cmp(const Entry *a, const Entry *b)
{
    if (a->is_dir != b->is_dir) {
        return a->is_dir ? -1 : 1;
    }

    int c = 0;

    if (g_sort_col == SORT_NAME) {
        c = sicmp(a->name, b->name);
    } else if (g_sort_col == SORT_TYPE) {
        char ta[16], tb[16];
        entry_type_label(a, ta);
        entry_type_label(b, tb);

        c = sicmp(ta, tb);
        if (!c) {
            c = sicmp(a->name, b->name);
        }
    } else {
        c = (a->size < b->size) ? -1 : (a->size > b->size ? 1 : 0);
        if (!c) {
            c = sicmp(a->name, b->name);
        }
    }

    return g_sort_desc ? -c : c;
}

void sort_entries(void)
{
    static Entry sorted[MAX_ENTRIES];
    static short idx[MAX_ENTRIES];
    for (int i = 0; i < g_nentries; i++) {
        const Entry *key = &g_entries[i];
        int j = i - 1;
        while (j >= 0 && entry_cmp(&g_entries[idx[j]], key) > 0) {
            idx[j + 1] = idx[j];
            j--;
        }
        idx[j + 1] = (short)i;
    }
    for (int i = 0; i < g_nentries; i++) {
        sorted[i] = g_entries[idx[i]];
    }

    if (g_nentries > 0) {
        memcpy(g_entries, sorted, (size_t)g_nentries * sizeof g_entries[0]);
    }
}

void load_preview(void)
{
    int raw = (g_sel >= 0 && g_sel < g_nvis) ? (int)g_vis_idx[g_sel] : -1;
    if (raw == g_prev_entry) {
        return;
    }

    g_prev_entry = raw;
    g_prev_len = 0;
    g_prev_binary = 0;
    g_prev_err = 0;
    g_prev_scroll = 0;
    g_prev_dir_dirs = g_prev_dir_files = g_prev_dir_capped = 0;
    thumb_free();

    if (raw < 0 || raw >= g_nentries) {
        return;
    }

    const Entry *e = &g_entries[raw];
    char full[300];
    join_path(full, sizeof full, g_dir, e->name);

    if (e->is_dir) {
        char pat[300];
        WIN32_FIND_DATAA fd;
        join_path(pat, sizeof pat, full, "*");

        HANDLE hf = FindFirstFileA(pat, &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            int seen = 0;
            do {
                if (fd.cFileName[0] == '.' &&
                    (!fd.cFileName[1] || (fd.cFileName[1] == '.' && !fd.cFileName[2]))) {
                    continue;
                }

                if (++seen > 256) {
                    g_prev_dir_capped = 1;
                    break;
                }

                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    g_prev_dir_dirs++;
                } else {
                    g_prev_dir_files++;
                }
            } while (FindNextFileA(hf, &fd));
            FindClose(hf);
        }

        return;
    }

    if (is_image_name(e->name)) {
        load_image_thumb(full);
        return;
    }

    if (is_video_name(e->name)) {
        return;
    }

    HANDLE h = CreateFileA(full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        g_prev_err = 1;
        return;
    }

    DWORD got = 0;
    if (ReadFile(h, g_prev_buf, PREVIEW_CAP, &got, NULL)) {
        g_prev_len = got;
        DWORD chk = got < 512 ? got : 512;
        int np = 0;
        for (DWORD i = 0; i < chk; i++) {
            BYTE b = g_prev_buf[i];
            if (b == 0) {
                g_prev_binary = 1;
                break;
            }

            if (b < 32 && b != '\t' && b != '\n' && b != '\r') {
                np++;
            }
        }

        if (chk > 0 && np * 8 > (int)chk) {
            g_prev_binary = 1;
        }
    } else {
        g_prev_err = 1;
    }

    CloseHandle(h);
}

void rebuild_filter(const char *keep_name)
{
    g_nvis = 0;
    for (int i = 0; i < g_nentries; i++) {
        if (str_contains_ci(g_entries[i].name, g_filter)) {
            g_vis_idx[g_nvis++] = (short)i;
        }
    }
    g_sel = -1;

    if (keep_name && keep_name[0]) {
        for (int i = 0; i < g_nvis; i++) {
            if (sicmp(g_entries[g_vis_idx[i]].name, keep_name) == 0) {
                g_sel = i;
                break;
            }
        }
    }

    if (g_sel < 0 && g_nvis > 0) {
        g_sel = 0;
    }

    sel_set_single(g_sel);
    g_scroll = 0;

    if (g_sel >= 0) {
        ensure_visible(g_sel);
    }

    g_prev_entry = -2;
    load_preview();
}

static void hist_push(const char *path)
{
    if (g_hist_pos >= 0 && sicmp(g_hist[g_hist_pos], path) == 0) {
        return;
    }

    if (g_hist_pos + 1 < MAX_HIST) {
        g_hist_pos++;
    } else {
        for (int i = 1; i < MAX_HIST; i++) {
            scpy(g_hist[i - 1], g_hist[i], sizeof g_hist[0]);
        }
        g_hist_pos = MAX_HIST - 1;
    }

    scpy(g_hist[g_hist_pos], path, sizeof g_hist[0]);
    g_hist_len = g_hist_pos + 1;
}

void refresh_dir_ex(const char *select_name, int record_hist)
{
    char pat[300], title[340];
    WIN32_FIND_DATAA fd;

    g_menu_open = 0;
    refresh_drives_and_places();
    g_nentries = g_ndirs = g_nfiles = 0;
    g_total_bytes = 0;
    g_status_msg[0] = 0;

    join_path(pat, sizeof pat, g_dir, "*");

    HANDLE hf = FindFirstFileA(pat, &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] == '.' &&
                (!fd.cFileName[1] || (fd.cFileName[1] == '.' && !fd.cFileName[2]))) {
                continue;
            }

            if (g_nentries >= MAX_ENTRIES) {
                break;
            }

            Entry *e = &g_entries[g_nentries++];
            scpy(e->name, fd.cFileName, sizeof e->name);
            e->attr = fd.dwFileAttributes;
            e->is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            e->size = ((U64)fd.nFileSizeHigh << 32) | (U64)fd.nFileSizeLow;

            if (e->is_dir) {
                g_ndirs++;
                e->size_s[0] = 0;
            } else {
                g_nfiles++;
                g_total_bytes += e->size;
                fmt_size(e->size, e->size_s, sizeof e->size_s);
            }
        } while (FindNextFileA(hf, &fd));
        FindClose(hf);
    }

    sort_entries();

    if (record_hist) {
        hist_push(g_dir);
    }

    ULARGE_INTEGER av, tot, fr;
    g_has_disk_info = GetDiskFreeSpaceExA(g_dir, &av, &tot, &fr) != 0 && tot.QuadPart > 0;
    g_disk_free = g_has_disk_info ? av.QuadPart : 0;
    g_disk_total = g_has_disk_info ? tot.QuadPart : 0;

    rebuild_filter(select_name);

    sfmt(title, sizeof title, "Files - %s", g_dir);

    if (g_hwnd) {
        SetWindowTextA(g_hwnd, title);
        inv_all();
    }
}

void go_hist(int delta)
{
    int np = g_hist_pos + delta;
    if (np < 0 || np >= g_hist_len) {
        return;
    }

    g_hist_pos = np;
    g_filter[0] = 0;
    g_inline_mode = INLINE_NONE;
    scpy(g_dir, g_hist[g_hist_pos], sizeof g_dir);
    refresh_dir_ex(NULL, 0);
}

/* -------------------------------------------------------- file operations */

typedef struct LaunchReq {
    char exe[300];
    char cmd[360];
    char cwd[300];
    int has_cwd;
} LaunchReq;

static DWORD WINAPI launch_worker(LPVOID arg)
{
    LaunchReq *req = (LaunchReq *)arg;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;

    if (CreateProcessA(req->exe, req->cmd, NULL, NULL, FALSE, 0, NULL,
                       req->has_cwd ? req->cwd : NULL, &si, &pi)) {
        if (pi.hProcess) {
            CloseHandle(pi.hProcess);
        }

        if (pi.hThread) {
            CloseHandle(pi.hThread);
        }
    }

    HeapFree(GetProcessHeap(), 0, req);
    return 0;
}

static int launch_proc(const char *exe, char *cmd, const char *cwd)
{
    LaunchReq *req = (LaunchReq *)HeapAlloc(GetProcessHeap(), 0, sizeof *req);
    if (!req) {
        return 0;
    }

    scpy(req->exe, exe ? exe : "", (int)sizeof req->exe);
    scpy(req->cmd, cmd ? cmd : "", (int)sizeof req->cmd);

    if (cwd && cwd[0]) {
        scpy(req->cwd, cwd, (int)sizeof req->cwd);
        req->has_cwd = 1;
    } else {
        req->cwd[0] = 0;
        req->has_cwd = 0;
    }

    HANDLE th = CreateThread(NULL, 0, launch_worker, req, 0, NULL);
    if (!th) {
        HeapFree(GetProcessHeap(), 0, req);
        return 0;
    }

    CloseHandle(th);
    return 1;
}

static void run_selected_exe(void)
{
    const Entry *e = sel_entry();
    if (!e || e->is_dir || !is_exe_name(e->name)) {
        return;
    }

    char full[300], cmd[260];
    join_path(full, sizeof full, g_dir, e->name);
    scpy(cmd, e->name, sizeof cmd);

    if (launch_proc(full, cmd, g_dir)) {
        sfmt(g_status_msg, sizeof g_status_msg, "Started %s", e->name);
    } else {
        sfmt(g_status_msg, sizeof g_status_msg, "Cannot start %s", e->name);
    }

    inv_all();
}

void open_selected_with(const char *prog, const char *title)
{
    const Entry *e = sel_entry();
    if (!e || e->is_dir) {
        return;
    }

    char full[300], cmd[340], exe[40];
    join_path(full, sizeof full, g_dir, e->name);
    sfmt(cmd, sizeof cmd, "%s \"%s\"", prog, full);
    sfmt(exe, sizeof exe, "C:\\PetraOS\\system\\%s.exe", prog);

    if (launch_proc(exe, cmd, NULL)) {
        sfmt(g_status_msg, sizeof g_status_msg, "Opened in %s", title);
    } else {
        sfmt(g_status_msg, sizeof g_status_msg, "Cannot launch %s", title);
    }

    inv_all();
}

void open_selected(void)
{
    const Entry *e = sel_entry();
    if (!e) {
        return;
    }

    if (e->is_dir) {
        char next[300];
        join_path(next, sizeof next, g_dir, e->name);
        navigate_to(next, NULL);
    } else if (is_exe_name(e->name)) {
        run_selected_exe();
    } else if (is_image_name(e->name)) {
        open_selected_with("images", "Images");
    } else if (is_video_name(e->name)) {
        open_selected_with("player", "Media Player");
    } else {
        open_selected_with("edit", "Edit");
    }
}

void copy_selected_path(void)
{
    const Entry *e = sel_entry();
    char full[300];

    if (e) {
        join_path(full, sizeof full, g_dir, e->name);
    } else {
        scpy(full, g_dir, sizeof full);
    }

    if (ui_clip_set(g_hwnd, full, mlen(full))) {
        scpy(g_status_msg, "Path copied", sizeof g_status_msg);
    }

    inv_all();
}

static int path_is_same_or_inside(const char *parent, const char *child)
{
    int pl = mlen(parent);
    while (pl > 3 && (parent[pl - 1] == '\\' || parent[pl - 1] == '/')) {
        pl--;
    }

    int cl = mlen(child);
    if (cl < pl) {
        return 0;
    }

    for (int i = 0; i < pl; i++) {
        char a = parent[i], b = child[i];
        if (a >= 'a' && a <= 'z') {
            a = (char)(a - 32);
        }

        if (b >= 'a' && b <= 'z') {
            b = (char)(b - 32);
        }

        if (a != b) {
            return 0;
        }
    }
    return cl == pl || child[pl] == '\\' || child[pl] == '/';
}

static int copy_tree(const char *src, const char *dst, int depth)
{
    if (depth > 32) {
        return 0;
    }

    if (!CreateDirectoryA(dst, NULL)) {
        DWORD attr = GetFileAttributesA(dst);
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            return 0;
        }
    }

    char pat[300];
    WIN32_FIND_DATAA fd;
    join_path(pat, sizeof pat, src, "*");

    HANDLE hf = FindFirstFileA(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        return 1;
    }

    int ok = 1;
    do {
        if (fd.cFileName[0] == '.' &&
            (!fd.cFileName[1] || (fd.cFileName[1] == '.' && !fd.cFileName[2]))) {
            continue;
        }

        char csrc[300], cdst[300];
        join_path(csrc, sizeof csrc, src, fd.cFileName);
        join_path(cdst, sizeof cdst, dst, fd.cFileName);

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!copy_tree(csrc, cdst, depth + 1)) {
                ok = 0;
            }
        } else {
            if (!CopyFileA(csrc, cdst, FALSE)) {
                ok = 0;
            }
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
    return ok;
}

int delete_tree(const char *path, int depth)
{
    if (depth > 32) {
        return 0;
    }

    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        return 0;
    }

    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return DeleteFileA(path) != 0;
    }

    char pat[300];
    WIN32_FIND_DATAA fd;
    join_path(pat, sizeof pat, path, "*");
    HANDLE hf = FindFirstFileA(pat, &fd);
    int ok = 1;

    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] == '.' &&
                (!fd.cFileName[1] || (fd.cFileName[1] == '.' && !fd.cFileName[2]))) {
                continue;
            }

            char child[300];
            join_path(child, sizeof child, path, fd.cFileName);

            if (!delete_tree(child, depth + 1)) {
                ok = 0;
            }
        } while (FindNextFileA(hf, &fd));
        FindClose(hf);
    }

    return RemoveDirectoryA(path) != 0 && ok;
}

int perform_copy_or_move(const char *src_path, const char *src_name, const char *dst_dir, int move,
                         char *final_name)
{
    char name[260], dst[300];

    DWORD sattr = GetFileAttributesA(src_path);
    if (sattr == INVALID_FILE_ATTRIBUTES) {
        return 0;
    }

    int is_dir = (sattr & FILE_ATTRIBUTE_DIRECTORY) != 0;

    scpy(name, src_name, sizeof name);
    join_path(dst, sizeof dst, dst_dir, name);

    if (is_dir && path_is_same_or_inside(src_path, dst_dir)) {
        return 0;
    }

    if (move) {
        if (sicmp(src_path, dst) == 0) {
            if (final_name) {
                scpy(final_name, name, 260);
            }

            return 1;
        }

        if (!MoveFileA(src_path, dst)) {
            if (GetLastError() != ERROR_NOT_SAME_DEVICE) {
                return 0;
            }

            if (GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES) {
                return 0;
            }

            int copied =
                is_dir ? copy_tree(src_path, dst, 0) : (CopyFileA(src_path, dst, TRUE) != 0);
            if (!copied || !delete_tree(src_path, 0)) {
                return 0;
            }
        }

        if (final_name) {
            scpy(final_name, name, 260);
        }

        return 1;
    }

    if (GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES) {
        const char *ext = is_dir ? NULL : file_ext(src_name);
        char base[220];

        int blen = ext ? (int)(ext - 1 - src_name) : mlen(src_name);
        if (blen < 0) {
            blen = 0;
        }

        if (blen >= (int)sizeof base) {
            blen = (int)sizeof(base) - 1;
        }

        memcpy(base, src_name, (size_t)blen);
        base[blen] = 0;
        for (int n = 1; n <= 99; n++) {
            if (ext && n == 1) {
                sfmt(name, sizeof name, "%s_copy.%s", base, ext);
            } else if (ext) {
                sfmt(name, sizeof name, "%s_copy%d.%s", base, n, ext);
            } else if (n == 1) {
                sfmt(name, sizeof name, "%s_copy", base);
            } else {
                sfmt(name, sizeof name, "%s_copy%d", base, n);
            }

            join_path(dst, sizeof dst, dst_dir, name);

            if (GetFileAttributesA(dst) == INVALID_FILE_ATTRIBUTES) {
                break;
            }
        }
    }

    if (is_dir) {
        if (!copy_tree(src_path, dst, 0)) {
            return 0;
        }
    } else {
        if (!CopyFileA(src_path, dst, TRUE)) {
            return 0;
        }
    }

    if (final_name) {
        scpy(final_name, name, 260);
    }

    return 1;
}

void clip_selected(int cut)
{
    int cnt = 0;
    scpy(g_clip_dir, g_dir, sizeof g_clip_dir);
    for (int i = 0; i < g_nvis; i++) {
        if (!g_sel_flags[i]) {
            continue;
        }

        const Entry *e = &g_entries[g_vis_idx[i]];
        scpy(g_clip_names[cnt], e->name, 260);
        g_clip_is_dir[cnt] = (BYTE)e->is_dir;
        cnt++;
    }

    if (cnt == 0) {
        const Entry *e = sel_entry();
        if (!e) {
            return;
        }

        scpy(g_clip_names[0], e->name, 260);
        g_clip_is_dir[0] = (BYTE)e->is_dir;
        cnt = 1;
    }

    g_clip_count = cnt;
    g_clip_cut = cut;

    if (cnt == 1) {
        sfmt(g_status_msg, sizeof g_status_msg, "%s %s", cut ? "Cut" : "Copied", g_clip_names[0]);
    } else {
        sfmt(g_status_msg, sizeof g_status_msg, "%s %d items", cut ? "Cut" : "Copied", cnt);
    }

    inv_all();
}

void paste_clip(void)
{
    if (g_clip_count <= 0) {
        return;
    }

    int was_cut = g_clip_cut;
    int ok_n = 0, fail_n = 0;
    char last_name[260];
    last_name[0] = 0;
    for (int i = 0; i < g_clip_count; i++) {
        char src[300], out_name[260];
        join_path(src, sizeof src, g_clip_dir, g_clip_names[i]);

        if (perform_copy_or_move(src, g_clip_names[i], g_dir, was_cut, out_name)) {
            ok_n++;
            scpy(last_name, out_name, sizeof last_name);
        } else {
            fail_n++;
        }
    }

    if (was_cut && ok_n > 0) {
        g_clip_count = 0;
    }

    if (ok_n > 0) {
        refresh_dir_ex(last_name[0] ? last_name : NULL, 0);

        if (fail_n == 0) {
            if (ok_n == 1) {
                sfmt(g_status_msg, sizeof g_status_msg, "%s %s", was_cut ? "Moved" : "Copied",
                     last_name);
            } else {
                sfmt(g_status_msg, sizeof g_status_msg, "%s %d items", was_cut ? "Moved" : "Copied",
                     ok_n);
            }
        } else {
            sfmt(g_status_msg, sizeof g_status_msg, "%s %d, %d failed",
                 was_cut ? "Moved" : "Copied", ok_n, fail_n);
        }
    } else {
        sfmt(g_status_msg, sizeof g_status_msg, "%s failed (error %u)", was_cut ? "Move" : "Copy",
             (unsigned)GetLastError());
    }

    inv_all();
}

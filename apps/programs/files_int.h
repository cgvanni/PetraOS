/* files_int.h -- shared by the files of the file manager.
 */
/* files.c - modern minimal file browser for PetraOS (and Windows).
 *
 * Layout:
 *   - Unified top bar: back/forward/up vector buttons, breadcrumb/address pill, search pill, + New
 *   - Quiet left sidebar: quick places & drives with live free-space indicators
 *   - Center sortable file list (Name / Type / Size) with right-click menu
 *   - Resizable right preview pane: live image thumbnails (PNG/JPEG/BMP/GIF/PPM/PGM), text & hex
 *   - Centered modal popup dialogs: New Folder, New File, Rename, Delete, and Move/Copy Folder
 * Picker
 */
#pragma once
#define UI_STATE __declspec(selectany)
#include "ui_kit.h"
#include "../../kernel/core/petra_dev_abi.h"

#define C_BLUE_DIM   RGB(44, 58, 92)
#define C_GREEN_DIM  RGB(42, 74, 56)
#define C_TEAL_DIM   RGB(38, 68, 66)
#define C_MAUVE_DIM  RGB(64, 50, 86)
#define C_YELLOW_DIM RGB(76, 66, 44)
#define C_RED_DIM    RGB(86, 42, 54)

#define HEADER_H  48
#define COL_HDR_H 28
#define STATUS_H  24
#define ROW_H     30
#define SIDEBAR_W 184
#define SCROLL_W  10

#define MAX_ENTRIES 512
#define MAX_DRIVES  26
#define MAX_CRUMBS  16
#define MAX_PLACES  10
#define MAX_PICK    128
#define PREVIEW_CAP 8192

typedef struct Entry {
    char name[260];
    DWORD attr;
    U64 size;
    int is_dir;
    char size_s[16];
} Entry;

typedef struct DriveInfo {
    char letter;
    int has_space;
    U64 freeb, total;
} DriveInfo;

typedef struct PlaceInfo {
    char label[24];
    char path[260];
} PlaceInfo;

typedef struct MenuItem {
    int id;
    char label[28];
    int enabled;
    int danger;
} MenuItem;

enum { FK_OTHER = 0, FK_DIR, FK_EXE, FK_IMG, FK_CODE, FK_BIN };
enum { SORT_NAME = 0, SORT_TYPE = 1, SORT_SIZE = 2 };
enum { INLINE_NONE = 0, INLINE_PATH, INLINE_SEARCH };
enum { DLG_NONE = 0, DLG_NEWDIR, DLG_NEWFILE, DLG_RENAME, DLG_DELETE, DLG_PICK };

enum {
    ID_NONE = 0,
    ID_BACK,
    ID_FWD,
    ID_UP,
    ID_REFRESH,
    ID_NEW_MENU,
    ID_PASTE_TOP,
    ID_SEARCH_BOX,
    ID_SEARCH_CLR,
    ID_NEWDIR,
    ID_NEWFILE,
    ID_RENAME,
    ID_COPY,
    ID_CUT,
    ID_PASTE,
    ID_MOVE_TO,
    ID_COPY_TO,
    ID_EDIT,
    ID_OPEN,
    ID_CPATH,
    ID_DELETE,
    ID_SELECT_ALL,
    ID_DLG_OK,
    ID_DLG_CANCEL,
    ID_PICK_UP,
    ID_WIN_DRIVE_ON,
    ID_CRUMB0 = 100,
    ID_DRIVE0 = 200,
    ID_PLACE0 = 240,
    ID_PICK_DRV0 = 260
};

/* files.c */
extern char g_filter[64];
extern int g_sel, g_sel_anchor, g_hover_row, g_scroll;
extern BYTE g_sel_flags[MAX_ENTRIES];
extern int g_sb_drag, g_sb_drag_y, g_sb_drag_scroll;
extern int g_inline_mode;
extern char g_edit_buf[300], g_edit_orig[300];
extern UiEdit g_edit;
extern int g_menu_open;
extern int g_menu_x, g_menu_y, g_menu_w, g_menu_h, g_menu_hover;
extern MenuItem g_menu_items[12];
extern int g_nmenu_items;
extern int g_dlg_mode;
extern int g_ndlg_btns, g_hover_dlg;
extern int g_pick_move;
extern char g_pick_src_dir[300], g_pick_names[MAX_ENTRIES][260], g_pick_dir[300];
extern int g_pick_count;
extern char g_pick_dirs[MAX_PICK][260];
extern int g_npick_dirs, g_pick_sel, g_pick_scroll, g_pick_hover;

/* files_fs.c */
extern HWND g_hwnd;
extern char g_dir[300];
extern PlaceInfo g_places[MAX_PLACES];
extern int g_nplaces;
extern int g_hist_len, g_hist_pos;
extern Entry g_entries[MAX_ENTRIES];
extern int g_nentries;
extern short g_vis_idx[MAX_ENTRIES];
extern int g_nvis, g_ndirs, g_nfiles;
extern U64 g_total_bytes, g_disk_free, g_disk_total;
extern int g_has_disk_info;
extern int g_sort_col, g_sort_desc;
extern int g_prev_entry;
extern BYTE g_prev_buf[PREVIEW_CAP];
extern DWORD g_prev_len;
extern int g_prev_binary, g_prev_err, g_prev_scroll;
extern int g_prev_dir_dirs, g_prev_dir_files, g_prev_dir_capped;
extern char g_status_msg[128];
extern char g_clip_dir[300], g_clip_names[MAX_ENTRIES][260];
extern BYTE g_clip_is_dir[MAX_ENTRIES];
extern int g_clip_count, g_clip_cut;
int is_clip_cut_name(const char *name);
int delete_tree(const char *path, int depth);
int file_kind(const char *name, int is_dir);
void entry_type_label(const Entry *e, char *out);
void parent_dir(const char *dir, char *out, int cap, char *child_out, int child_cap);
void sort_entries(void);
void load_preview(void);
void rebuild_filter(const char *keep_name);
void refresh_dir_ex(const char *select_name, int record_hist);
void go_hist(int delta);
void open_selected_with(const char *prog, const char *title);
void open_selected(void);
void copy_selected_path(void);
int perform_copy_or_move(const char *src_path, const char *src_name, const char *dst_dir, int move,
                         char *final_name);
void clip_selected(int cut);
void paste_clip(void);

/* files_draw.c */
extern HFONT g_font, g_font_bold;
extern int g_cw, g_ch;
extern int g_char_w, g_char_h;
extern DriveInfo g_drives[MAX_DRIVES];
extern int g_ndrives;
extern unsigned int g_ntfs_status;
void mount_windows_drive(void);
extern UiBtn g_hdr_btns[32];
extern int g_nhdr_btns, g_hover_hdr;
extern RECT g_path_pill, g_search_pill;
extern int g_crumbs_right;
extern char g_crumb_paths[MAX_CRUMBS][300];
extern int g_ncrumbs;
extern UiBtn g_side_btns[32];
extern int g_nside_btns, g_hover_side;
extern RECT g_col_name, g_col_type, g_col_size;
extern int g_hover_col;
extern UiBtn g_insp_btns[8];
extern int g_ninsp_btns, g_hover_insp;
extern int g_prev_w;
extern int g_split_drag, g_hover_split;
extern RECT g_dlg_card, g_dlg_input;
extern UiBtn g_dlg_btns[12];
extern RECT g_pick_list_r;
extern HDC g_bb_dc;
extern HBITMAP g_bb_bmp;
extern HGDIOBJ g_bb_old_bmp, g_bb_old_font;
extern int g_bb_w, g_bb_h;
int list_right_edge(void);
void thumb_free(void);
void load_image_thumb(const char *path);
void paint(HDC dst, const RECT *rc);

static inline void inv_all(void)
{
    if (g_hwnd) {
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

static inline const Entry *sel_entry(void)
{
    return (g_sel >= 0 && g_sel < g_nvis) ? &g_entries[g_vis_idx[g_sel]] : NULL;
}

static inline int is_row_selected(int vidx)
{
    return vidx >= 0 && vidx < g_nvis && g_sel_flags[vidx] != 0;
}

static inline int sel_count(void)
{
    int n = 0;
    for (int i = 0; i < g_nvis; i++) {
        if (g_sel_flags[i]) {
            n++;
        }
    }
    return n;
}

static inline void sel_clear(void) { memset(g_sel_flags, 0, sizeof g_sel_flags); }

static inline void sel_set_single(int vidx)
{
    sel_clear();
    g_sel = g_sel_anchor = vidx;

    if (vidx >= 0 && vidx < g_nvis) {
        g_sel_flags[vidx] = 1;
    }
}

static inline void sel_select_all(void)
{
    for (int i = 0; i < g_nvis; i++) {
        g_sel_flags[i] = 1;
    }

    if (g_nvis > 0 && g_sel < 0) {
        g_sel = 0;
    }

    if (g_sel_anchor < 0 && g_nvis > 0) {
        g_sel_anchor = 0;
    }
}

static inline void sel_select_range(int a, int b)
{
    if (g_nvis <= 0) {
        return;
    }

    if (a < 0) {
        a = 0;
    }

    if (b < 0) {
        b = 0;
    }

    if (a >= g_nvis) {
        a = g_nvis - 1;
    }

    if (b >= g_nvis) {
        b = g_nvis - 1;
    }

    int lo = a < b ? a : b, hi = a > b ? a : b;
    for (int i = lo; i <= hi; i++) {
        g_sel_flags[i] = 1;
    }
}

static inline const char *file_ext(const char *name)
{
    const char *dot = NULL;
    for (const char *p = name; *p; p++) {
        if (*p == '.') {
            dot = p + 1;
        }
    }
    return dot;
}

static inline int is_exe_name(const char *n)
{
    const char *e = file_ext(n);
    return e && sicmp(e, "exe") == 0;
}

static inline int is_image_name(const char *n) { return file_kind(n, 0) == FK_IMG; }

static inline int is_video_name(const char *n)
{
    const char *e = file_ext(n);
    return e && (sicmp(e, "webm") == 0 || sicmp(e, "mkv") == 0);
}

static inline COLORREF kind_color(int k)
{
    static const COLORREF cols[] = {C_SUBTEXT, C_YELLOW, C_GREEN, C_TEAL, C_BLUE, C_MAUVE};
    return cols[k];
}

static inline COLORREF kind_dim(int k)
{
    static const COLORREF dims[] = {C_SURFACE0, C_YELLOW_DIM, C_GREEN_DIM,
                                    C_TEAL_DIM, C_BLUE_DIM,   C_MAUVE_DIM};
    return dims[k];
}

static inline void fmt_size(U64 n, char *out, int cap)
{
    if (n < 1024) {
        sfmt(out, cap, "%u B", (unsigned)n);
    } else if (n < 1024ULL * 1024) {
        sfmt(out, cap, "%u.%u KB", (unsigned)(n / 1024), (unsigned)((n % 1024) * 10 / 1024));
    } else if (n < 1024ULL * 1024 * 1024) {
        sfmt(out, cap, "%u.%u MB", (unsigned)(n >> 20), (unsigned)(((n & 0xFFFFFu) * 10) >> 20));
    } else {
        sfmt(out, cap, "%u.%u GB", (unsigned)(n >> 30), (unsigned)(((n & 0x3FFFFFFFu) * 10) >> 30));
    }
}

static inline void join_path(char *out, int cap, const char *dir, const char *name)
{
    scpy(out, dir, cap);

    int n = mlen(out);
    if (n > 0 && out[n - 1] != '\\') {
        scat(out, "\\", cap);
    }

    scat(out, name, cap);
}

static inline int is_root_dir(const char *dir) { return mlen(dir) <= 3 && dir[1] == ':'; }

static inline int sidebar_w(void) { return g_cw >= 520 ? SIDEBAR_W : 0; }

static inline int list_top(void) { return HEADER_H + COL_HDR_H; }

static inline int list_bottom(void) { return g_ch - STATUS_H; }

static inline int visible_rows(void)
{
    int h = list_bottom() - list_top();
    return h > ROW_H ? h / ROW_H : 1;
}

static inline void clamp_scroll(void)
{
    int max_s = g_nvis - visible_rows();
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

static inline void ensure_visible(int idx)
{
    if (idx < 0) {
        return;
    }

    int vis = visible_rows();

    if (idx < g_scroll) {
        g_scroll = idx;
    } else if (idx >= g_scroll + vis) {
        g_scroll = idx - vis + 1;
    }

    clamp_scroll();
}

static inline void navigate_to(const char *dir, const char *select_name)
{
    g_filter[0] = 0;
    g_inline_mode = INLINE_NONE;
    scpy(g_dir, dir, sizeof g_dir);
    refresh_dir_ex(select_name, 1);
}

static inline void go_up(void)
{
    if (is_root_dir(g_dir)) {
        return;
    }

    char next[300], old_name[260];
    parent_dir(g_dir, next, sizeof next, old_name, sizeof old_name);
    navigate_to(next, old_name);
}

static inline void go_drive(char drv)
{
    char next[4] = {drv, ':', '\\', 0};
    navigate_to(next, NULL);
}

static inline void bb_free(void)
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

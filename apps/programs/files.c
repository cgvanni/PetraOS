/* files.c -- the file manager: dialogs, menus, window procedure.
 */
#include "files_int.h"

char g_filter[64];
int g_sel = -1, g_sel_anchor = -1, g_hover_row = -1, g_scroll = 0;
BYTE g_sel_flags[MAX_ENTRIES];
static DWORD g_last_split_ms;

static DWORD g_last_click_ms;
static int g_last_click_row = -1;
int g_sb_drag, g_sb_drag_y, g_sb_drag_scroll;

/* Inline path/search edit OR modal dialog text edit */
int g_inline_mode;
char g_edit_buf[300], g_edit_orig[300];
UiEdit g_edit;

/* Floating menu (right-click context menu or + New popover) */
int g_menu_open;
int g_menu_x, g_menu_y, g_menu_w, g_menu_h, g_menu_hover = -1;
MenuItem g_menu_items[12];
int g_nmenu_items;

/* Centered modal dialog */
int g_dlg_mode;
int g_ndlg_btns, g_hover_dlg = -1;

/* Folder picker state (DLG_PICK) */
int g_pick_move;
char g_pick_src_dir[300], g_pick_names[MAX_ENTRIES][260], g_pick_dir[300];
int g_pick_count;
char g_pick_dirs[MAX_PICK][260];
int g_npick_dirs, g_pick_sel = -1, g_pick_scroll, g_pick_hover = -1;
static DWORD g_pick_click_ms;
static int g_pick_click_row = -1;

/* ----------------------------------------------------- dialogs & editing */

static void set_edit_text(const char *s, int sel_all)
{
    int cap = (g_inline_mode == INLINE_SEARCH) ? (int)sizeof(g_filter) : (int)sizeof(g_edit_buf);
    scpy(g_edit_orig, s, sizeof g_edit_orig);
    ui_edit_init(&g_edit, g_edit_buf, cap, s);
    g_edit.bg = C_CRUST;

    if (g_inline_mode != INLINE_PATH && g_inline_mode != INLINE_SEARCH) {
        g_edit.forbid = "\\/:*?\"<>|";
    }

    if (sel_all && g_edit.len > 0) {
        ui_edit_select_all(&g_edit);
    }
}

static void pick_scan_dir(const char *dir)
{
    scpy(g_pick_dir, dir, sizeof g_pick_dir);
    g_npick_dirs = 0;
    g_pick_sel = -1;
    g_pick_scroll = 0;
    g_pick_hover = -1;
    char pat[300];
    WIN32_FIND_DATAA fd;
    join_path(pat, sizeof pat, g_pick_dir, "*");

    HANDLE hf = FindFirstFileA(pat, &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                continue;
            }

            if (fd.cFileName[0] == '.' &&
                (!fd.cFileName[1] || (fd.cFileName[1] == '.' && !fd.cFileName[2]))) {
                continue;
            }

            if (g_npick_dirs >= MAX_PICK) {
                break;
            }

            scpy(g_pick_dirs[g_npick_dirs++], fd.cFileName, 260);
        } while (FindNextFileA(hf, &fd));
        FindClose(hf);
    }

    for (int i = 1; i < g_npick_dirs; i++) {
        char tmp[260];
        scpy(tmp, g_pick_dirs[i], 260);
        int j = i - 1;
        while (j >= 0 && sicmp(g_pick_dirs[j], tmp) > 0) {
            scpy(g_pick_dirs[j + 1], g_pick_dirs[j], 260);
            j--;
        }
        scpy(g_pick_dirs[j + 1], tmp, 260);
    }
}

static void open_inline(int mode, const char *initial)
{
    g_menu_open = 0;
    g_dlg_mode = DLG_NONE;
    g_inline_mode = mode;
    set_edit_text(initial, mode == INLINE_PATH);
    inv_all();
}

static void open_input_dialog(int mode, const char *initial)
{
    g_menu_open = 0;
    g_inline_mode = INLINE_NONE;
    g_dlg_mode = mode;
    g_hover_dlg = -1;
    set_edit_text(initial, 1);
    inv_all();
}

static void start_new_folder(void)
{
    char name[64], full[300];
    scpy(name, "NewFolder", sizeof name);
    for (int n = 1; n <= 99; n++) {
        if (n > 1) {
            wsprintfA(name, "NewFolder%d", n);
        }

        join_path(full, sizeof full, g_dir, name);

        if (GetFileAttributesA(full) == INVALID_FILE_ATTRIBUTES) {
            break;
        }
    }
    open_input_dialog(DLG_NEWDIR, name);
}

static void start_new_file(void)
{
    char name[64], full[300];
    scpy(name, "untitled.txt", sizeof name);
    for (int n = 1; n <= 99; n++) {
        if (n > 1) {
            wsprintfA(name, "untitled%d.txt", n);
        }

        join_path(full, sizeof full, g_dir, name);

        if (GetFileAttributesA(full) == INVALID_FILE_ATTRIBUTES) {
            break;
        }
    }
    open_input_dialog(DLG_NEWFILE, name);
}

static void start_rename(void)
{
    const Entry *e = sel_entry();
    if (!e) {
        return;
    }

    open_input_dialog(DLG_RENAME, e->name);
}

static void start_delete(void)
{
    if (sel_count() == 0 && !sel_entry()) {
        return;
    }

    g_menu_open = 0;
    g_inline_mode = INLINE_NONE;
    g_dlg_mode = DLG_DELETE;
    g_hover_dlg = -1;
    inv_all();
}

static void start_pick_dest(int move)
{
    int cnt = 0;
    scpy(g_pick_src_dir, g_dir, sizeof g_pick_src_dir);
    for (int i = 0; i < g_nvis; i++) {
        if (!g_sel_flags[i]) {
            continue;
        }

        scpy(g_pick_names[cnt++], g_entries[g_vis_idx[i]].name, 260);
    }

    if (cnt == 0) {
        const Entry *e = sel_entry();
        if (!e) {
            return;
        }

        scpy(g_pick_names[0], e->name, 260);
        cnt = 1;
    }

    g_pick_count = cnt;
    g_menu_open = 0;
    g_inline_mode = INLINE_NONE;
    g_dlg_mode = DLG_PICK;
    g_hover_dlg = -1;
    g_pick_move = move;
    pick_scan_dir(g_dir);
    inv_all();
}

static void close_dialog(void)
{
    g_dlg_mode = DLG_NONE;
    g_hover_dlg = -1;
    inv_all();
}

static void commit_dialog(void)
{
    int mode = g_dlg_mode;
    g_dlg_mode = DLG_NONE;

    if (mode == DLG_DELETE) {
        int ok_n = 0, fail_n = 0, total = 0;
        int keep = g_sel;
        for (int i = 0; i < g_nvis; i++) {
            if (!g_sel_flags[i]) {
                continue;
            }

            total++;
            char full[300];
            join_path(full, sizeof full, g_dir, g_entries[g_vis_idx[i]].name);

            if (delete_tree(full, 0)) {
                ok_n++;
            } else {
                fail_n++;
            }
        }

        if (total == 0) {
            const Entry *e = sel_entry();
            if (!e) {
                inv_all();
                return;
            }

            char full[300];
            join_path(full, sizeof full, g_dir, e->name);

            if (delete_tree(full, 0)) {
                ok_n++;
            } else {
                fail_n++;
            }
        }

        if (ok_n > 0) {
            refresh_dir_ex(NULL, 0);

            if (keep >= g_nvis) {
                keep = g_nvis - 1;
            }

            sel_set_single(keep);
            g_prev_entry = -2;
            load_preview();

            if (fail_n == 0) {
                if (ok_n == 1) {
                    scpy(g_status_msg, "Deleted", sizeof g_status_msg);
                } else {
                    sfmt(g_status_msg, sizeof g_status_msg, "Deleted %d items", ok_n);
                }
            } else {
                sfmt(g_status_msg, sizeof g_status_msg, "Deleted %d, %d failed", ok_n, fail_n);
            }
        } else {
            sfmt(g_status_msg, sizeof g_status_msg, "Delete failed (error %u)",
                 (unsigned)GetLastError());
        }

        inv_all();
        return;
    }

    if (mode == DLG_PICK) {
        int ok_n = 0, fail_n = 0;
        char last_name[260];
        last_name[0] = 0;
        for (int i = 0; i < g_pick_count; i++) {
            char src[300], out_name[260];
            join_path(src, sizeof src, g_pick_src_dir, g_pick_names[i]);

            if (perform_copy_or_move(src, g_pick_names[i], g_pick_dir, g_pick_move, out_name)) {
                ok_n++;
                scpy(last_name, out_name, sizeof last_name);
            } else {
                fail_n++;
            }
        }

        if (ok_n > 0) {
            refresh_dir_ex(sicmp(g_pick_dir, g_dir) == 0 && last_name[0] ? last_name : NULL, 0);

            if (fail_n == 0) {
                if (ok_n == 1) {
                    sfmt(g_status_msg, sizeof g_status_msg, "%s to %s",
                         g_pick_move ? "Moved" : "Copied", g_pick_dir);
                } else {
                    sfmt(g_status_msg, sizeof g_status_msg, "%s %d items to %s",
                         g_pick_move ? "Moved" : "Copied", ok_n, g_pick_dir);
                }
            } else {
                sfmt(g_status_msg, sizeof g_status_msg, "%s %d, %d failed",
                     g_pick_move ? "Moved" : "Copied", ok_n, fail_n);
            }
        } else {
            sfmt(g_status_msg, sizeof g_status_msg, "%s failed (error %u)",
                 g_pick_move ? "Move" : "Copy", (unsigned)GetLastError());
        }

        inv_all();
        return;
    }

    while (g_edit.len > 0 && g_edit_buf[g_edit.len - 1] == ' ') {
        g_edit_buf[--g_edit.len] = 0;
    }

    if (!g_edit_buf[0] ||
        (g_edit_buf[0] == '.' && (!g_edit_buf[1] || (g_edit_buf[1] == '.' && !g_edit_buf[2])))) {
        inv_all();
        return;
    }

    char dst[300];
    join_path(dst, sizeof dst, g_dir, g_edit_buf);

    if (mode == DLG_RENAME) {
        if (lstrcmpA(g_edit_buf, g_edit_orig) == 0) {
            inv_all();
            return;
        }

        char src[300];
        join_path(src, sizeof src, g_dir, g_edit_orig);

        if (MoveFileA(src, dst)) {
            refresh_dir_ex(g_edit_buf, 0);
            sfmt(g_status_msg, sizeof g_status_msg, "Renamed to %s", g_edit_buf);
        } else {
            sfmt(g_status_msg, sizeof g_status_msg, "Rename failed (error %u)",
                 (unsigned)GetLastError());
        }
    } else if (mode == DLG_NEWDIR) {
        if (CreateDirectoryA(dst, NULL)) {
            g_filter[0] = 0;
            refresh_dir_ex(g_edit_buf, 0);
            sfmt(g_status_msg, sizeof g_status_msg, "Created %s", g_edit_buf);
        } else {
            sfmt(g_status_msg, sizeof g_status_msg, "Create folder failed (error %u)",
                 (unsigned)GetLastError());
        }
    } else if (mode == DLG_NEWFILE) {
        HANDLE h =
            CreateFileA(dst, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            g_filter[0] = 0;
            refresh_dir_ex(g_edit_buf, 0);
            sfmt(g_status_msg, sizeof g_status_msg, "Created %s", g_edit_buf);
        } else {
            sfmt(g_status_msg, sizeof g_status_msg, "Create file failed (error %u)",
                 (unsigned)GetLastError());
        }
    }

    inv_all();
}

static void commit_inline(void)
{
    int mode = g_inline_mode;
    g_inline_mode = INLINE_NONE;

    if (mode == INLINE_SEARCH) {
        scpy(g_filter, g_edit_buf, sizeof g_filter);
        rebuild_filter(NULL);
        inv_all();
        return;
    }

    if (mode == INLINE_PATH && g_edit_buf[0]) {
        char target[300];
        GetFullPathNameA(g_edit_buf, sizeof target, target, NULL);

        DWORD attr = GetFileAttributesA(target);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            navigate_to(target, NULL);
        } else {
            sfmt(g_status_msg, sizeof g_status_msg, "Folder not found: %s", g_edit_buf);
            inv_all();
        }
    } else {
        inv_all();
    }
}

static void cancel_inline(void)
{
    int mode = g_inline_mode;
    g_inline_mode = INLINE_NONE;

    if (mode == INLINE_SEARCH && g_filter[0]) {
        g_filter[0] = 0;
        rebuild_filter(NULL);
    }

    inv_all();
}

static int edit_is_active(void)
{
    return g_inline_mode != INLINE_NONE || g_dlg_mode == DLG_NEWDIR || g_dlg_mode == DLG_NEWFILE ||
           g_dlg_mode == DLG_RENAME;
}

static void sync_live_search(void)
{
    if (g_inline_mode == INLINE_SEARCH) {
        scpy(g_filter, g_edit_buf, sizeof g_filter);
        rebuild_filter(NULL);
    }

    inv_all();
}

/* ----------------------------------------------------------- interactions */

static void add_menu_item(int id, const char *lbl, int enabled, int danger)
{
    if (g_nmenu_items >= 12) {
        return;
    }

    MenuItem *it = &g_menu_items[g_nmenu_items++];
    it->id = id;
    scpy(it->label, lbl, sizeof it->label);
    it->enabled = enabled;
    it->danger = danger;
}

static void open_menu(int x, int y, int w)
{
    g_menu_w = w;
    g_menu_h = g_nmenu_items * 26 + 10;
    g_menu_x = x;
    g_menu_y = y;

    if (g_menu_x + g_menu_w > g_cw - 6) {
        g_menu_x = g_cw - g_menu_w - 6;
    }

    if (g_menu_y + g_menu_h > g_ch - 6) {
        g_menu_y = g_ch - g_menu_h - 6;
    }

    if (g_menu_x < 6) {
        g_menu_x = 6;
    }

    if (g_menu_y < 6) {
        g_menu_y = 6;
    }

    g_menu_hover = -1;
    g_menu_open = 1;
    inv_all();
}

static void open_new_popover(void)
{
    g_nmenu_items = 0;
    add_menu_item(ID_NEWDIR, "New Folder", 1, 0);
    add_menu_item(ID_NEWFILE, "New File", 1, 0);
    int bx = g_cw - 160, by = HEADER_H + 2;
    for (int i = 0; i < g_nhdr_btns; i++) {
        if (g_hdr_btns[i].id == ID_NEW_MENU) {
            bx = g_hdr_btns[i].r.right - 148;
            by = g_hdr_btns[i].r.bottom + 4;
        }
    }
    open_menu(bx, by, 148);
}

static void open_ctx_menu(int x, int y, int on_row)
{
    g_nmenu_items = 0;
    int sc = sel_count();

    const Entry *e = on_row ? sel_entry() : NULL;
    if (e && sc > 1) {
        char lbl[28];
        sfmt(lbl, sizeof lbl, "Copy (%d)", sc);
        add_menu_item(ID_COPY, lbl, 1, 0);
        sfmt(lbl, sizeof lbl, "Cut (%d)", sc);
        add_menu_item(ID_CUT, lbl, 1, 0);

        if (g_clip_count > 0) {
            add_menu_item(ID_PASTE, "Paste", 1, 0);
        }

        add_menu_item(ID_MOVE_TO, "Move to...", 1, 0);
        add_menu_item(ID_COPY_TO, "Copy to...", 1, 0);
        add_menu_item(ID_SELECT_ALL, "Select All", g_nvis > 0, 0);
        sfmt(lbl, sizeof lbl, "Delete (%d)", sc);
        add_menu_item(ID_DELETE, lbl, 1, 1);
    } else if (e) {
        add_menu_item(ID_OPEN,
                      e->is_dir ? "Open"
                                : (is_exe_name(e->name)
                                       ? "Run"
                                       : (is_image_name(e->name)
                                              ? "View"
                                              : (is_video_name(e->name) ? "Play" : "Open"))),
                      1, 0);

        if (!e->is_dir) {
            add_menu_item(ID_EDIT, "Open in Edit", 1, 0);
        }

        add_menu_item(ID_RENAME, "Rename", 1, 0);
        add_menu_item(ID_COPY, "Copy", 1, 0);
        add_menu_item(ID_CUT, "Cut", 1, 0);

        if (g_clip_count > 0) {
            add_menu_item(ID_PASTE, "Paste", 1, 0);
        }

        add_menu_item(ID_MOVE_TO, "Move to...", 1, 0);
        add_menu_item(ID_COPY_TO, "Copy to...", 1, 0);
        add_menu_item(ID_CPATH, "Copy Path", 1, 0);
        add_menu_item(ID_SELECT_ALL, "Select All", g_nvis > 0, 0);
        add_menu_item(ID_DELETE, "Delete", 1, 1);
    } else {
        add_menu_item(ID_NEWDIR, "New Folder", 1, 0);
        add_menu_item(ID_NEWFILE, "New File", 1, 0);

        if (g_clip_count > 0) {
            add_menu_item(ID_PASTE, "Paste", 1, 0);
        }

        add_menu_item(ID_SELECT_ALL, "Select All", g_nvis > 0, 0);
        add_menu_item(ID_REFRESH, "Refresh", 1, 0);
    }

    open_menu(x, y, 168);
}

static void on_action(int id)
{
    if (g_inline_mode && id != ID_SEARCH_CLR) {
        g_inline_mode = INLINE_NONE;
    }

    g_menu_open = 0;

    if (id >= ID_CRUMB0 && id < ID_CRUMB0 + g_ncrumbs) {
        navigate_to(g_crumb_paths[id - ID_CRUMB0], NULL);
        return;
    }

    if (id >= ID_DRIVE0 && id < ID_DRIVE0 + g_ndrives) {
        go_drive(g_drives[id - ID_DRIVE0].letter);
        return;
    }

    if (id >= ID_PLACE0 && id < ID_PLACE0 + g_nplaces) {
        navigate_to(g_places[id - ID_PLACE0].path, NULL);
        return;
    }

    if (id >= ID_PICK_DRV0 && id < ID_PICK_DRV0 + g_ndrives) {
        char r[4] = {g_drives[id - ID_PICK_DRV0].letter, ':', '\\', 0};
        pick_scan_dir(r);
        inv_all();
        return;
    }

    switch (id) {
    case ID_BACK: go_hist(-1); break;
    case ID_FWD: go_hist(1); break;
    case ID_UP: go_up(); break;
    case ID_REFRESH: refresh_dir_ex(sel_entry() ? sel_entry()->name : NULL, 0); break;
    case ID_NEW_MENU: open_new_popover(); break;
    case ID_PASTE_TOP:
    case ID_PASTE: paste_clip(); break;
    case ID_SEARCH_CLR:
        g_filter[0] = 0;
        g_inline_mode = INLINE_NONE;
        rebuild_filter(NULL);
        inv_all();
        break;
    case ID_NEWDIR: start_new_folder(); break;
    case ID_NEWFILE: start_new_file(); break;
    case ID_RENAME: start_rename(); break;
    case ID_COPY: clip_selected(0); break;
    case ID_CUT: clip_selected(1); break;
    case ID_MOVE_TO: start_pick_dest(1); break;
    case ID_COPY_TO: start_pick_dest(0); break;
    case ID_EDIT: open_selected_with("edit", "Edit"); break;
    case ID_OPEN: open_selected(); break;
    case ID_CPATH: copy_selected_path(); break;
    case ID_SELECT_ALL:
        sel_select_all();
        inv_all();
        break;
    case ID_DELETE: start_delete(); break;
    case ID_DLG_OK: commit_dialog(); break;
    case ID_DLG_CANCEL: close_dialog(); break;
    case ID_WIN_DRIVE_ON: mount_windows_drive(); break;
    case ID_PICK_UP:
        if (!is_root_dir(g_pick_dir)) {
            char up[300];
            parent_dir(g_pick_dir, up, sizeof up, NULL, 0);
            pick_scan_dir(up);
            inv_all();
        }

        break;
    }
}

static int hit_row(int x, int y)
{
    int lx = sidebar_w(), rx = list_right_edge();

    int list_r = rx - (g_nvis > visible_rows() ? SCROLL_W : 0);
    if (x < lx || x >= list_r || y < list_top() || y >= list_bottom()) {
        return -1;
    }

    int idx = g_scroll + (y - list_top()) / ROW_H;
    return (idx >= 0 && idx < g_nvis) ? idx : -1;
}

static int hit_col(int x, int y)
{
    if (pt_in(&g_col_name, x, y)) {
        return SORT_NAME;
    }

    if (pt_in(&g_col_type, x, y)) {
        return SORT_TYPE;
    }

    if (pt_in(&g_col_size, x, y)) {
        return SORT_SIZE;
    }

    return -1;
}

static int hit_split(int x, int y)
{
    int sx = list_right_edge();
    return sx < g_cw && x >= sx - 4 && x <= sx + 5 && y >= HEADER_H && y < list_bottom();
}

static int hit_pick_row(int x, int y)
{
    if (!pt_in(&g_pick_list_r, x, y)) {
        return -1;
    }

    int idx = g_pick_scroll + (y - (g_pick_list_r.top + 4)) / 26;
    return (idx >= 0 && idx < g_npick_dirs) ? idx : -1;
}

static int g_tracking_leave = 0;

static LRESULT CALLBACK wndproc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        g_cw = LOWORD(lp);
        g_ch = HIWORD(lp);
        g_menu_open = 0;
        clamp_scroll();
        inv_all();
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hw, &ps);
        paint(dc, &ps.rcPaint);
        EndPaint(hw, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        ui_track_mouse_leave(hw, &g_tracking_leave);
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (edit_is_active() && ui_edit_mousemove(&g_edit, hw, g_font, x)) {
            inv_all();
            return 0;
        }

        if (g_dlg_mode != DLG_NONE) {
            int hd = ui_btn_hit(g_dlg_btns, g_ndlg_btns, x, y);

            int hp = (g_dlg_mode == DLG_PICK) ? hit_pick_row(x, y) : -1;
            if (hd != g_hover_dlg || hp != g_pick_hover) {
                g_hover_dlg = hd;
                g_pick_hover = hp;
                inv_all();
            }

            return 0;
        }

        if (g_split_drag) {
            int npw = g_cw - x;
            if (npw < 210) {
                npw = 210;
            }

            if (npw > g_cw - sidebar_w() - 250) {
                npw = g_cw - sidebar_w() - 250;
            }

            if (npw != g_prev_w) {
                g_prev_w = npw;
                inv_all();
            }

            return 0;
        }

        if (g_sb_drag) {
            int vis = visible_rows(), sbh = list_bottom() - list_top(), max_s = g_nvis - vis;

            if (max_s > 0 && sbh > 28) {
                int th = sbh * vis / g_nvis;
                if (th < 28) {
                    th = 28;
                }

                int old_s = g_scroll;
                g_scroll = g_sb_drag_scroll + (y - g_sb_drag_y) * max_s / (sbh - th);
                clamp_scroll();

                if (g_scroll != old_s) {
                    inv_all();
                }
            }

            return 0;
        }

        if (g_menu_open) {
            int mh = (x >= g_menu_x + 5 && x < g_menu_x + g_menu_w - 5 && y >= g_menu_y + 5 &&
                      y < g_menu_y + g_menu_h - 5)
                         ? (y - (g_menu_y + 5)) / 26
                         : -1;
            if (mh >= g_nmenu_items) {
                mh = -1;
            }

            if (mh != g_menu_hover) {
                g_menu_hover = mh;
                inv_all();
            }

            return 0;
        }

        int hh = ui_btn_hit(g_hdr_btns, g_nhdr_btns, x, y);
        int hs = ui_btn_hit(g_side_btns, g_nside_btns, x, y);
        int hi = ui_btn_hit(g_insp_btns, g_ninsp_btns, x, y);

        int hc = hit_col(x, y), hr = hit_row(x, y), hsp = hit_split(x, y);
        if (hh != g_hover_hdr || hs != g_hover_side || hi != g_hover_insp || hc != g_hover_col ||
            hr != g_hover_row || hsp != g_hover_split) {
            g_hover_hdr = hh;
            g_hover_side = hs;
            g_hover_insp = hi;
            g_hover_col = hc;
            g_hover_row = hr;
            g_hover_split = hsp;
            inv_all();
        }

        return 0;
    }
    case WM_MOUSELEAVE:
        g_tracking_leave = 0;
        g_hover_hdr = g_hover_side = g_hover_insp = g_hover_col = g_hover_row = g_hover_dlg =
            g_pick_hover = -1;
        g_hover_split = 0;
        inv_all();
        return 0;
    case WM_RBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);

        if (g_dlg_mode != DLG_NONE) {
            return 0;
        }

        if (g_inline_mode) {
            cancel_inline();
        }

        int hr = hit_row(x, y);
        if (hr >= 0) {
            if (!is_row_selected(hr)) {
                sel_set_single(hr);
                load_preview();
            } else {
                g_sel = hr;
            }

            open_ctx_menu(x, y, 1);
            return 0;
        }

        if (x >= sidebar_w() && x < list_right_edge() && y >= list_top() && y < list_bottom()) {
            open_ctx_menu(x, y, 0);
            return 0;
        }

        if (g_menu_open) {
            g_menu_open = 0;
            inv_all();
        }

        return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);

        if (g_dlg_mode != DLG_NONE) {
            int hd = ui_btn_hit(g_dlg_btns, g_ndlg_btns, x, y);
            if (hd >= 0 && g_dlg_btns[hd].enabled) {
                on_action(g_dlg_btns[hd].id);
                return 0;
            }

            if (edit_is_active() && ui_edit_mousedown(&g_edit, hw, g_font, x, y,
                                                      (GetKeyState(VK_SHIFT) & 0x8000) != 0)) {
                inv_all();
                return 0;
            }

            if (g_dlg_mode == DLG_PICK) {
                int pr = hit_pick_row(x, y);
                if (pr >= 0) {
                    DWORD now = GetTickCount();
                    int dbl = (pr == g_pick_click_row) && (now - g_pick_click_ms <= 450);
                    g_pick_click_row = pr;
                    g_pick_click_ms = now;
                    g_pick_sel = pr;

                    if (dbl) {
                        char nxt[300];
                        join_path(nxt, sizeof nxt, g_pick_dir, g_pick_dirs[pr]);
                        pick_scan_dir(nxt);
                        g_pick_click_row = -1;
                    }

                    inv_all();
                    return 0;
                }
            }

            if (!pt_in(&g_dlg_card, x, y)) {
                close_dialog();
            }

            return 0;
        }

        if (g_menu_open) {
            int idx = (x >= g_menu_x + 5 && x < g_menu_x + g_menu_w - 5 && y >= g_menu_y + 5 &&
                       y < g_menu_y + g_menu_h - 5)
                          ? (y - (g_menu_y + 5)) / 26
                          : -1;
            g_menu_open = 0;

            if (idx >= 0 && idx < g_nmenu_items && g_menu_items[idx].enabled) {
                on_action(g_menu_items[idx].id);
                return 0;
            }

            inv_all();
            return 0;
        }

        if (g_inline_mode &&
            ui_edit_mousedown(&g_edit, hw, g_font, x, y, (GetKeyState(VK_SHIFT) & 0x8000) != 0)) {
            inv_all();
            return 0;
        }

        int hh = ui_btn_hit(g_hdr_btns, g_nhdr_btns, x, y);
        if (hh >= 0) {
            if (g_hdr_btns[hh].enabled) {
                on_action(g_hdr_btns[hh].id);
            }

            return 0;
        }

        if (pt_in(&g_search_pill, x, y)) {
            open_inline(INLINE_SEARCH, g_filter);
            return 0;
        }

        if (pt_in(&g_path_pill, x, y) && x >= g_crumbs_right) {
            open_inline(INLINE_PATH, g_dir);
            return 0;
        }

        if (g_inline_mode) {
            cancel_inline();
            return 0;
        }

        int hs = ui_btn_hit(g_side_btns, g_nside_btns, x, y);
        if (hs >= 0) {
            on_action(g_side_btns[hs].id);
            return 0;
        }

        int hi = ui_btn_hit(g_insp_btns, g_ninsp_btns, x, y);
        if (hi >= 0) {
            on_action(g_insp_btns[hi].id);
            return 0;
        }

        if (hit_split(x, y)) {
            DWORD now = GetTickCount();
            if (now - g_last_split_ms <= 400) {
                g_prev_w = 300;
                g_last_split_ms = 0;
                inv_all();
                return 0;
            }

            g_last_split_ms = now;
            g_split_drag = 1;
            SetCapture(hw);
            inv_all();
            return 0;
        }

        int hc = hit_col(x, y);
        if (hc >= 0) {
            const Entry *se = sel_entry();
            char keep[260];
            scpy(keep, se ? se->name : "", sizeof keep);

            if (g_sort_col == hc) {
                g_sort_desc = !g_sort_desc;
            } else {
                g_sort_col = hc;
                g_sort_desc = (hc == SORT_SIZE);
            }

            sort_entries();
            rebuild_filter(keep);
            inv_all();
            return 0;
        }

        int rx = list_right_edge(), vis = visible_rows();
        if (g_nvis > vis && x >= rx - SCROLL_W && x < rx && y >= list_top() && y < list_bottom()) {
            g_sb_drag = 1;
            g_sb_drag_y = y;
            g_sb_drag_scroll = g_scroll;
            SetCapture(hw);
            inv_all();
            return 0;
        }

        int hr = hit_row(x, y);
        if (hr >= 0) {
            int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            DWORD now = GetTickCount();
            int dbl = !ctrl && !shift && (hr == g_last_click_row) && (now - g_last_click_ms <= 450);
            g_last_click_row = hr;
            g_last_click_ms = now;

            if (shift) {
                if (!ctrl) {
                    sel_clear();
                }

                sel_select_range(g_sel_anchor >= 0 ? g_sel_anchor : (g_sel >= 0 ? g_sel : hr), hr);
                g_sel = hr;
                load_preview();
                inv_all();
            } else if (ctrl) {
                g_sel_flags[hr] = (BYTE)(!g_sel_flags[hr]);
                g_sel = g_sel_anchor = hr;
                load_preview();
                inv_all();
            } else {
                if (hr != g_sel || sel_count() != 1) {
                    sel_set_single(hr);
                    load_preview();
                    inv_all();
                }

                if (dbl) {
                    g_last_click_row = -1;
                    open_selected();
                }
            }
        } else if (x >= sidebar_w() && x < list_right_edge() && y >= list_top() &&
                   y < list_bottom()) {
            if (sel_count() > 0) {
                sel_clear();
                g_sel = g_sel_anchor = -1;
                load_preview();
                inv_all();
            }
        }

        return 0;
    }
    case WM_LBUTTONUP:
        if (ui_edit_mouseup(&g_edit)) {
            inv_all();
            return 0;
        }

        if (g_split_drag || g_sb_drag) {
            g_split_drag = g_sb_drag = 0;
            ReleaseCapture();
            inv_all();
        }

        return 0;
    case WM_MOUSEWHEEL: {
        short delta = (short)HIWORD(wp);

        if (g_dlg_mode == DLG_PICK) {
            g_pick_scroll -= (delta / 120) * 2;

            if (g_pick_scroll < 0) {
                g_pick_scroll = 0;
            }

            inv_all();
            return 0;
        }

        if (g_dlg_mode != DLG_NONE) {
            return 0;
        }

        POINT pt;

        if (GetCursorPos(&pt)) {
            ScreenToClient(hw, &pt);

            if (pt.x >= list_right_edge() && pt.y >= HEADER_H && pt.y < list_bottom()) {
                g_prev_scroll -= (delta / 120) * 3;

                if (g_prev_scroll < 0) {
                    g_prev_scroll = 0;
                }

                inv_all();
                return 0;
            }
        }

        g_scroll -= (delta / 120) * 3;
        clamp_scroll();
        inv_all();
        return 0;
    }
    case WM_CHAR:
        if (edit_is_active() && ui_edit_char(&g_edit, wp)) {
            sync_live_search();
        }

        return 0;
    case WM_KEYDOWN: {
        if (g_menu_open && wp == VK_ESCAPE) {
            g_menu_open = 0;
            inv_all();
            return 0;
        }

        if (g_dlg_mode == DLG_DELETE) {
            if (wp == VK_RETURN) {
                commit_dialog();
                return 0;
            }

            if (wp == VK_ESCAPE) {
                close_dialog();
                return 0;
            }

            return 0;
        }

        if (g_dlg_mode == DLG_PICK) {
            if (wp == VK_ESCAPE) {
                close_dialog();
                return 0;
            }

            if (wp == VK_RETURN) {
                commit_dialog();
                return 0;
            }

            if (wp == VK_BACK) {
                on_action(ID_PICK_UP);
                return 0;
            }

            return 0;
        }

        if (edit_is_active()) {
            int changed = 0;

            if (wp == VK_RETURN) {
                if (g_dlg_mode != DLG_NONE) {
                    commit_dialog();
                } else {
                    commit_inline();
                }

                return 0;
            }

            if (wp == VK_ESCAPE) {
                if (g_dlg_mode != DLG_NONE) {
                    close_dialog();
                } else {
                    cancel_inline();
                }

                return 0;
            }

            if (ui_edit_keydown(&g_edit, hw, wp, &changed)) {
                if (changed) {
                    sync_live_search();
                } else {
                    inv_all();
                }
            }

            return 0;
        }

        if (GetKeyState(VK_MENU) & 0x8000) {
            if (wp == VK_LEFT) {
                go_hist(-1);
                return 0;
            }

            if (wp == VK_RIGHT) {
                go_hist(1);
                return 0;
            }

            if (wp == VK_UP) {
                go_up();
                return 0;
            }
        }

        if (GetKeyState(VK_CONTROL) & 0x8000) {
            int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

            if (wp == 'A') {
                sel_select_all();
                inv_all();
                return 0;
            }

            if (wp == 'C') {
                clip_selected(0);
                return 0;
            }

            if (wp == 'X') {
                clip_selected(1);
                return 0;
            }

            if (wp == 'V') {
                paste_clip();
                return 0;
            }

            if (wp == 'N') {
                if (shift) {
                    start_new_folder();
                } else {
                    start_new_file();
                }

                return 0;
            }

            if (wp == 'L') {
                open_inline(INLINE_PATH, g_dir);
                return 0;
            }

            if (wp == 'F') {
                open_inline(INLINE_SEARCH, g_filter);
                return 0;
            }
        }

        int prev = g_sel, vis = visible_rows();
        int shift_nav = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        switch (wp) {
        case VK_UP:
            if (g_sel > 0) {
                g_sel--;
            } else if (g_sel < 0 && g_nvis > 0) {
                g_sel = 0;
            }

            break;
        case VK_DOWN:
            if (g_sel + 1 < g_nvis) {
                g_sel++;
            }

            break;
        case VK_PRIOR: g_sel = g_sel > vis ? g_sel - vis : 0; break;
        case VK_NEXT: g_sel = g_sel + vis < g_nvis ? g_sel + vis : g_nvis - 1; break;
        case VK_HOME:
            if (g_nvis > 0) {
                g_sel = 0;
            }

            break;
        case VK_END:
            if (g_nvis > 0) {
                g_sel = g_nvis - 1;
            }

            break;
        case VK_F2: start_rename(); return 0;
        case VK_RETURN: open_selected(); return 0;
        case VK_BACK: go_up(); return 0;
        case VK_DELETE: start_delete(); return 0;
        case VK_F5: refresh_dir_ex(sel_entry() ? sel_entry()->name : NULL, 0); return 0;
        case VK_ESCAPE:
            if (g_filter[0]) {
                g_filter[0] = 0;
                rebuild_filter(NULL);
                inv_all();
                return 0;
            }

            DestroyWindow(hw);
            return 0;
        default: return 0;
        }

        if (g_sel >= 0 && g_sel < g_nvis && (g_sel != prev || (!shift_nav && sel_count() != 1))) {
            if (shift_nav) {
                sel_clear();
                sel_select_range(g_sel_anchor >= 0 ? g_sel_anchor : (prev >= 0 ? prev : 0), g_sel);
            } else {
                sel_set_single(g_sel);
            }

            ensure_visible(g_sel);
            load_preview();
            inv_all();
        }

        return 0;
    }
    case WM_SYSKEYDOWN:
        if (wp == VK_LEFT) {
            go_hist(-1);
            return 0;
        }

        if (wp == VK_RIGHT) {
            go_hist(1);
            return 0;
        }

        if (wp == VK_UP) {
            go_up();
            return 0;
        }

        return DefWindowProcA(hw, msg, wp, lp);
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hw, msg, wp, lp);
}

void entry(void)
{
    WNDCLASSEXA wc;
    RECT wr = {0, 0, g_cw, g_ch};
    MSG msg;

    const char *cl = GetCommandLineA();
    char prog[260], arg[260];
    next_arg(&cl, prog, sizeof prog);

    if (next_arg(&cl, arg, sizeof arg) && arg[0]) {
        GetFullPathNameA(arg, sizeof g_dir, g_dir, NULL);
    } else if (!GetCurrentDirectoryA(sizeof g_dir, g_dir) || !g_dir[0]) {
        scpy(g_dir, "C:\\", sizeof g_dir);
    }

    g_font = CreateFontA(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, FIXED_PITCH, "Consolas");
    g_font_bold = CreateFontA(-14, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, FIXED_PITCH, "Consolas");

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "PetraFiles";
    RegisterClassExA(&wc);

    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    g_hwnd = CreateWindowExA(0, "PetraFiles", "Files", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top,
                             NULL, NULL, wc.hInstance, NULL);
    if (!g_hwnd) {
        ExitProcess(1);
    }

    RECT cr;

    if (GetClientRect(g_hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
        g_cw = cr.right;
        g_ch = cr.bottom;
    }

    ui_measure_font(g_hwnd, g_font, &g_char_w, &g_char_h);

    refresh_dir_ex(NULL, 1);
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    thumb_free();
    bb_free();
    DeleteObject(g_font);
    DeleteObject(g_font_bold);
    ExitProcess(0);
}

/* filedlg.c -- modal Open / Save / Pick-Folder file dialog for Win32 apps
 * (comdlg32 GetOpenFileName/GetSaveFileName and shell IFileOpenDialog/IFileSaveDialog).
 *
 * Uses the same window-manager client pattern as gui_msgbox() in desktop.c.
 * Directory enumeration (vfs_readdir/vfs_stat) always runs on the calling
 * thread inside gui_filedlg()'s wait loop, never inside the WM callback.
 */
#include "gui.h"
#include "file32.h"

#define FDLG_W       660
#define FDLG_H       460
#define FDLG_PAD     14
#define FDLG_SIDE_W  128
#define FDLG_TOP_H   40
#define FDLG_BOT_H   86
#define FDLG_ROW_H   26
#define FDLG_MAX_ENT 256
#define FDLG_MAX_PL  8

typedef struct FdEnt {
    char name[96];
    u64 size;
    u8 is_dir;
} FdEnt;

typedef struct FdPlace {
    char label[20];
    char path[VFS_PATH];
    Rect r;
} FdPlace;

typedef struct FileDlg {
    int used;
    Window *w;
    struct Process *owner;
    int mode; /* 0=Open, 1=Save, 2=Pick folder */
    int overwrite_prompt, confirming;
    int done, ok, nav_pending, confirm_pending;
    char cur_dir[VFS_PATH];
    char nav_dir[VFS_PATH];
    char name[256];
    char def_ext[32];
    char result[VFS_PATH];
    int name_len, name_cur, name_anchor, name_scroll;
    int name_drag, name_click_cnt, name_click_pos;
    u64 name_click_us;
    FdEnt ent[FDLG_MAX_ENT];
    int nent, sel, scroll, hover_row;
    FdPlace pl[FDLG_MAX_PL];
    int npl, hover_pl;
    Rect r_up, r_path, r_list, r_edit, r_ok, r_cancel;
    int hover_btn; /* 0=none, 1=up, 2=ok, 3=cancel, 4=sb */
    int sb_drag, sb_drag_off;
    u64 last_click_us;
    int last_click_row;
    u32 serial;
} FileDlg;

static FileDlg s_fdlg[UI_FILEDLGS];

static void fdlg_join(const char *dir, const char *leaf, char *out, usize cap)
{
    usize dl = kstrlen(dir);
    int sep = dl > 0 && dir[dl - 1] != '\\' && dir[dl - 1] != '/';
    ksnprintf(out, cap, sep ? "%s\\%s" : "%s%s", dir, leaf);
}

static void fdlg_parent(const char *dir, char *out, usize cap)
{
    kstrlcpy(out, dir, cap);
    usize n = kstrlen(out);
    while (n > 3 && (out[n - 1] == '\\' || out[n - 1] == '/')) {
        out[--n] = 0;
    }
    while (n > 3 && out[n - 1] != '\\' && out[n - 1] != '/') {
        n--;
    }

    if (n <= 3) {
        if (n >= 2 && out[1] == ':') {
            out[2] = '\\';
            out[3] = 0;
        }
    } else {
        out[n - 1] = 0;
    }
}

static void fdlg_fmt_size(u64 sz, char *out, usize cap)
{
    if (sz >= (1ull << 20)) {
        ksnprintf(out, cap, "%llu.%u MB", sz >> 20, (u32)(((sz & 0xFFFFFull) * 10) >> 20));
    } else if (sz >= 1024) {
        ksnprintf(out, cap, "%llu KB", (sz + 1023) >> 10);
    } else {
        ksnprintf(out, cap, "%llu B", sz);
    }
}

static void fdlg_layout(FileDlg *d)
{
    i32 cw = FDLG_W, ch = FDLG_H;
    d->r_up = rect_wh(FDLG_PAD, 10, 44, 26);
    d->r_path = rect(d->r_up.x1 + 8, 10, cw - FDLG_PAD, 36);
    i32 body_y0 = FDLG_TOP_H + 6;
    i32 body_y1 = ch - FDLG_BOT_H;
    d->r_list = rect(FDLG_PAD + FDLG_SIDE_W + 10, body_y0, cw - FDLG_PAD, body_y1);
    d->r_edit = rect(FDLG_PAD + 82, body_y1 + 12, cw - FDLG_PAD, body_y1 + 40);
    d->r_cancel = rect_wh(cw - FDLG_PAD - 88, ch - 36, 88, 28);
    d->r_ok = rect_wh(d->r_cancel.x0 - 10 - 96, ch - 36, 96, 28);
    i32 py = body_y0;
    for (int i = 0; i < d->npl; i++) {
        d->pl[i].r = rect_wh(FDLG_PAD, py, FDLG_SIDE_W, 26);
        py += 30;
    }
}

static void fdlg_scan_places(FileDlg *d)
{
    static const struct {
        const char *lbl;
        const char *path;
    } cands[] = {
        {"Home", "C:\\Home"},
        {"Desktop", "C:\\Home\\Desktop"},
        {"Documents", "C:\\Home\\Documents"},
        {"Downloads", "C:\\Home\\Downloads"},
        {"Pictures", "C:\\Home\\Pictures"},
        {"Drive C:", "C:\\"},
        {"Drive W:", "W:\\"},
    };
    d->npl = 0;
    for (usize i = 0; i < sizeof cands / sizeof cands[0] && d->npl < FDLG_MAX_PL; i++) {
        FsStat st;

        if (vfs_stat(cands[i].path, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
            kstrlcpy(d->pl[d->npl].label, cands[i].lbl, sizeof d->pl[0].label);
            kstrlcpy(d->pl[d->npl].path, cands[i].path, sizeof d->pl[0].path);
            d->npl++;
        }
    }
    fdlg_layout(d);
}

static void fdlg_sort(FileDlg *d)
{
    for (int i = 1; i < d->nent; i++) {
        FdEnt key = d->ent[i];
        int j = i - 1;
        while (j >= 0) {
            int swap = 0;

            if (d->ent[j].is_dir != key.is_dir) {
                swap = !d->ent[j].is_dir && key.is_dir;
            } else {
                swap = kstricmp(d->ent[j].name, key.name) > 0;
            }

            if (!swap) {
                break;
            }

            d->ent[j + 1] = d->ent[j];
            j--;
        }
        d->ent[j + 1] = key;
    }
}

static void fdlg_scan_dir(FileDlg *d)
{
    char full[VFS_PATH];

    if (vfs_full(d->nav_dir, full)) {
        kstrlcpy(d->cur_dir, full, sizeof d->cur_dir);
    } else {
        kstrlcpy(d->cur_dir, "C:\\", sizeof d->cur_dir);
    }

    d->nent = 0;
    d->sel = -1;
    d->scroll = 0;
    d->hover_row = -1;

    u64 cookie = 0;
    FsStat st;
    while (d->nent < FDLG_MAX_ENT && vfs_readdir(d->cur_dir, &cookie, &st) == 1) {
        if (kstrcmp(st.name, ".") == 0 || kstrcmp(st.name, "..") == 0) {
            continue;
        }

        int is_dir = (st.attr & FS_ATTR_DIR) != 0;
        if (d->mode == 2 && !is_dir) {
            continue;
        }

        FdEnt *e = &d->ent[d->nent++];
        kstrlcpy(e->name, st.name, sizeof e->name);
        e->size = st.size;
        e->is_dir = (u8)is_dir;
    }
    fdlg_sort(d);
}

static int fdlg_vis_rows(const FileDlg *d)
{
    i32 h = d->r_list.y1 - d->r_list.y0 - 4;
    return h > 0 ? h / FDLG_ROW_H : 1;
}

static void fdlg_clamp_scroll(FileDlg *d)
{
    int vis = fdlg_vis_rows(d);
    int max_sc = d->nent > vis ? d->nent - vis : 0;

    if (d->scroll < 0) {
        d->scroll = 0;
    }

    if (d->scroll > max_sc) {
        d->scroll = max_sc;
    }
}

static int fdlg_sb_rect(const FileDlg *d, Rect *track, Rect *thumb)
{
    int vis = fdlg_vis_rows(d);
    if (d->nent <= vis) {
        return 0;
    }

    Rect tr = rect(d->r_list.x1 - 10, d->r_list.y0 + 4, d->r_list.x1 - 4, d->r_list.y1 - 4);
    i32 th = tr.y1 - tr.y0;

    i32 kh = (i32)((i64)th * vis / d->nent);
    if (kh < 24) {
        kh = 24;
    }

    if (kh > th) {
        kh = th;
    }

    int max_sc = d->nent - vis;
    i32 ty = tr.y0 + (max_sc > 0 ? (i32)((i64)(th - kh) * d->scroll / max_sc) : 0);

    if (track) {
        *track = tr;
    }

    if (thumb) {
        *thumb = rect(tr.x0, ty, tr.x1, ty + kh);
    }

    return 1;
}

static void fdlg_draw(FileDlg *d)
{
    if (!d->w) {
        return;
    }

    Surface s = wm_client(d->w);
    gfx_fill(&s, NULL, rect(0, 0, s.w, s.h), C_BASE);

    /* Top bar: Up button + current path pill */
    gfx_round(&s, NULL, d->r_up, 6, d->hover_btn == 1 ? C_SURFACE1 : C_SURFACE0);
    gfx_round_frame(&s, NULL, d->r_up, 6, C_SURFACE2);
    {
        i32 tw = gfx_text_w(&font_ui_bold, "Up", 2);
        gfx_text(&s, NULL, d->r_up.x0 + (d->r_up.x1 - d->r_up.x0 - tw) / 2,
                 d->r_up.y0 + (d->r_up.y1 - d->r_up.y0 - font_ui_bold.height) / 2, &font_ui_bold,
                 "Up", 2, C_TEXT, -1);
    }
    gfx_round(&s, NULL, d->r_path, 6, C_MANTLE);
    gfx_round_frame(&s, NULL, d->r_path, 6, C_SURFACE1);
    {
        char cnt[24];
        ksnprintf(cnt, sizeof cnt, "%d %s", d->nent, d->nent == 1 ? "item" : "items");
        i32 cw_txt = gfx_text_w(&font_ui_sm, cnt, -1);
        gfx_text(&s, NULL, d->r_path.x1 - cw_txt - 10,
                 d->r_path.y0 + (d->r_path.y1 - d->r_path.y0 - font_ui_sm.height) / 2, &font_ui_sm,
                 cnt, -1, C_OVERLAY1, -1);
        Rect clip = rect(d->r_path.x0 + 8, d->r_path.y0, d->r_path.x1 - cw_txt - 16, d->r_path.y1);
        gfx_text(&s, &clip, d->r_path.x0 + 10,
                 d->r_path.y0 + (d->r_path.y1 - d->r_path.y0 - font_ui.height) / 2, &font_ui,
                 d->cur_dir, -1, C_TEXT, -1);
    }

    /* Left sidebar: Places */
    for (int i = 0; i < d->npl; i++) {
        Rect r = d->pl[i].r;

        int act = kstricmp(d->cur_dir, d->pl[i].path) == 0;
        if (act) {
            gfx_round(&s, NULL, r, 6, C_SURFACE1);
        } else if (d->hover_pl == i) {
            gfx_round(&s, NULL, r, 6, C_SURFACE0);
        }

        gfx_text(&s, &r, r.x0 + 10, r.y0 + (r.y1 - r.y0 - font_ui.height) / 2,
                 act ? &font_ui_bold : &font_ui, d->pl[i].label, -1, act ? C_BLUE : C_SUBTEXT, -1);
    }

    /* File list box */
    gfx_round(&s, NULL, d->r_list, 6, C_MANTLE);
    gfx_round_frame(&s, NULL, d->r_list, 6, C_SURFACE1);
    int vis = fdlg_vis_rows(d);
    Rect sb_tr, sb_th;
    int has_sb = fdlg_sb_rect(d, &sb_tr, &sb_th);
    i32 row_x1 = has_sb ? d->r_list.x1 - 14 : d->r_list.x1 - 3;
    for (int row = 0; row < vis && d->scroll + row < d->nent; row++) {
        int idx = d->scroll + row;
        const FdEnt *e = &d->ent[idx];
        Rect rr = rect(d->r_list.x0 + 3, d->r_list.y0 + 2 + row * FDLG_ROW_H, row_x1,
                       d->r_list.y0 + 2 + (row + 1) * FDLG_ROW_H);

        if (idx == d->sel) {
            gfx_round(&s, NULL, rr, 4, C_SURFACE1);
        } else if (idx == d->hover_row) {
            gfx_round(&s, NULL, rr, 4, C_SURFACE0);
        }

        if (e->is_dir) {
            gfx_round(&s, NULL, rect_wh(rr.x0 + 8, rr.y0 + 5, 6, 3), 1, C_YELLOW);
            gfx_round(&s, NULL, rect_wh(rr.x0 + 8, rr.y0 + 7, 14, 11), 2, C_YELLOW);
        } else {
            gfx_round(&s, NULL, rect_wh(rr.x0 + 10, rr.y0 + 5, 10, 14), 2, C_OVERLAY1);
            gfx_fill(&s, NULL, rect_wh(rr.x0 + 17, rr.y0 + 5, 3, 3), C_SURFACE0);
        }

        Rect nclip = rect(rr.x0 + 28, rr.y0, rr.x1 - 78, rr.y1);
        gfx_text(&s, &nclip, rr.x0 + 28, rr.y0 + (FDLG_ROW_H - font_ui.height) / 2,
                 e->is_dir ? &font_ui_bold : &font_ui, e->name, -1,
                 idx == d->sel ? C_TEXT : (e->is_dir ? C_LAVENDER : C_TEXT), -1);

        if (!e->is_dir) {
            char sz[24];
            fdlg_fmt_size(e->size, sz, sizeof sz);
            i32 sw = gfx_text_w(&font_ui_sm, sz, -1);
            gfx_text(&s, &rr, rr.x1 - sw - 8, rr.y0 + (FDLG_ROW_H - font_ui_sm.height) / 2,
                     &font_ui_sm, sz, -1, C_OVERLAY1, -1);
        }
    }

    if (has_sb) {
        gfx_round(&s, NULL, sb_tr, 3, C_BASE);
        gfx_round(&s, NULL, sb_th, 3, (d->sb_drag || d->hover_btn == 4) ? C_BLUE : C_SURFACE2);
    }

    if (d->nent == 0) {
        gfx_text(&s, &d->r_list, d->r_list.x0 + 16, d->r_list.y0 + 14, &font_ui, "(empty folder)",
                 -1, C_OVERLAY0, -1);
    }

    /* Bottom bar: File name label + edit box + Save/Open & Cancel buttons */
    const char *lbl = d->mode == 2 ? "Folder:" : "File name:";
    gfx_text(&s, NULL, FDLG_PAD, d->r_edit.y0 + (d->r_edit.y1 - d->r_edit.y0 - font_ui.height) / 2,
             &font_ui, lbl, -1, C_SUBTEXT, -1);
    gfx_round(&s, NULL, d->r_edit, 6, C_MANTLE);
    gfx_round_frame(&s, NULL, d->r_edit, 6, C_BLUE);
    {
        Rect ec = rect(d->r_edit.x0 + 8, d->r_edit.y0 + 2, d->r_edit.x1 - 8, d->r_edit.y1 - 2);
        i32 inner_w = ec.x1 - ec.x0;
        i32 ty = d->r_edit.y0 + (d->r_edit.y1 - d->r_edit.y0 - font_ui.height) / 2;
        i32 cur_px = gfx_text_w(&font_ui, d->name, d->name_cur);
        i32 tot_px = gfx_text_w(&font_ui, d->name, d->name_len);

        if (cur_px - d->name_scroll > inner_w - 4) {
            d->name_scroll = cur_px - inner_w + 4;
        }

        if (cur_px - d->name_scroll < 0) {
            d->name_scroll = cur_px;
        }

        if (tot_px <= inner_w) {
            d->name_scroll = 0;
        } else if (d->name_scroll > tot_px - inner_w + 6) {
            d->name_scroll = tot_px - inner_w + 6;
        }

        if (d->name_scroll < 0) {
            d->name_scroll = 0;
        }

        if (d->name_cur != d->name_anchor && d->name_len > 0) {
            int lo = d->name_cur < d->name_anchor ? d->name_cur : d->name_anchor;
            int hi = d->name_cur < d->name_anchor ? d->name_anchor : d->name_cur;
            i32 x0 = ec.x0 + gfx_text_w(&font_ui, d->name, lo) - d->name_scroll;
            i32 x1 = ec.x0 + gfx_text_w(&font_ui, d->name, hi) - d->name_scroll;

            if (x0 < ec.x0) {
                x0 = ec.x0;
            }

            if (x1 > ec.x1) {
                x1 = ec.x1;
            }

            if (x1 > x0) {
                gfx_fill(&s, &ec, rect(x0, ty - 1, x1, ty + font_ui.height + 1), C_SURFACE1);
            }
        }

        gfx_text(&s, &ec, ec.x0 - d->name_scroll, ty, &font_ui, d->name, d->name_len, C_TEXT, -1);

        i32 cx = ec.x0 + cur_px - d->name_scroll;
        if (cx >= ec.x0 && cx < ec.x1) {
            gfx_fill(&s, &ec, rect_wh(cx, ty, 2, font_ui.height), C_BLUE);
        }
    }

    /* Buttons */
    const char *ok_lbl = d->mode == 1 ? "Save" : (d->mode == 2 ? "Select" : "Open");
    gfx_round(&s, NULL, d->r_ok, 6, d->hover_btn == 2 ? C_LAVENDER : C_BLUE);
    {
        i32 tw = gfx_text_w(&font_ui_bold, ok_lbl, -1);
        gfx_text(&s, NULL, d->r_ok.x0 + (d->r_ok.x1 - d->r_ok.x0 - tw) / 2,
                 d->r_ok.y0 + (d->r_ok.y1 - d->r_ok.y0 - font_ui_bold.height) / 2, &font_ui_bold,
                 ok_lbl, -1, C_CRUST, -1);
    }
    gfx_round(&s, NULL, d->r_cancel, 6, d->hover_btn == 3 ? C_SURFACE1 : C_SURFACE0);
    gfx_round_frame(&s, NULL, d->r_cancel, 6, C_SURFACE2);
    {
        i32 tw = gfx_text_w(&font_ui, "Cancel", 6);
        gfx_text(&s, NULL, d->r_cancel.x0 + (d->r_cancel.x1 - d->r_cancel.x0 - tw) / 2,
                 d->r_cancel.y0 + (d->r_cancel.y1 - d->r_cancel.y0 - font_ui.height) / 2, &font_ui,
                 "Cancel", 6, C_TEXT, -1);
    }

    wm_damage_all(d->w);
}

Window *gui_filedlg_ui(int slot, u32 *serial, UiItemFn item, void *ctx)
{
    const FileDlg *d = &s_fdlg[slot];
    if (!d->used || !d->w || d->done) {
        return NULL;
    }

    *serial = d->serial;

    if (!item) {
        return d->w;
    }

    const char *ok = d->mode == 1 ? "Save" : d->mode == 2 ? "Select" : "Open";
    item(ctx, 'b', "Up", 2, d->r_up);
    item(ctx, 't', d->cur_dir, (i32)kstrlen(d->cur_dir), d->r_path);
    for (int i = 0; i < d->npl; i++) {
        item(ctx, 't', d->pl[i].label, (i32)kstrlen(d->pl[i].label), d->pl[i].r);
    }
    for (int row = 0; row < fdlg_vis_rows(d) && d->scroll + row < d->nent; row++) {
        const FdEnt *e = &d->ent[d->scroll + row];
        char nm[100];
        ksnprintf(nm, sizeof nm, e->is_dir ? "%s\\" : "%s", e->name);
        item(ctx, 't', nm, (i32)kstrlen(nm),
             rect(d->r_list.x0 + 3, d->r_list.y0 + 2 + row * FDLG_ROW_H, d->r_list.x1 - 14,
                  d->r_list.y0 + 2 + (row + 1) * FDLG_ROW_H));
    }
    item(ctx, 't', "File name:", 10, rect(FDLG_PAD, d->r_edit.y0, d->r_edit.x0 - 4, d->r_edit.y1));
    item(ctx, 'e', d->name, d->name_len, d->r_edit);
    item(ctx, 'b', ok, (i32)kstrlen(ok), d->r_ok);
    item(ctx, 'b', "Cancel", 6, d->r_cancel);
    return d->w;
}

static void fdlg_request_nav(FileDlg *d, const char *dir)
{
    kstrlcpy(d->nav_dir, dir, sizeof d->nav_dir);
    d->nav_pending = 1;
    sched_wake(d);
}

static void fdlg_request_ok(FileDlg *d)
{
    d->confirm_pending = 1;
    sched_wake(d);
}

static void fdlg_cancel(FileDlg *d)
{
    if (d->done) {
        return;
    }

    d->ok = 0;
    d->done = 1;

    if (d->w) {
        Window *w = d->w;
        d->w = NULL;
        wm_destroy(w);
    }

    sched_wake(d);
}

static void fdlg_set_name(FileDlg *d, const char *s)
{
    d->name_len = (int)kstrlcpy(d->name, s ? s : "", sizeof d->name);
    d->name_cur = d->name_anchor = d->name_len;
    d->name_scroll = 0;
    d->name_drag = 0;
}

static int fdlg_word_ch(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static int fdlg_word_left(const char *s, int pos)
{
    if (pos <= 0) {
        return 0;
    }

    pos--;
    while (pos > 0 && s[pos] == ' ') {
        pos--;
    }

    if (fdlg_word_ch(s[pos])) {
        while (pos > 0 && fdlg_word_ch(s[pos - 1])) {
            pos--;
        }
    } else {
        while (pos > 0 && !fdlg_word_ch(s[pos - 1]) && s[pos - 1] != ' ') {
            pos--;
        }
    }

    return pos;
}

static int fdlg_word_right(const char *s, int len, int pos)
{
    if (pos >= len) {
        return len;
    }

    if (fdlg_word_ch(s[pos])) {
        while (pos < len && fdlg_word_ch(s[pos])) {
            pos++;
        }
    } else if (s[pos] != ' ') {
        while (pos < len && !fdlg_word_ch(s[pos]) && s[pos] != ' ') {
            pos++;
        }
    }

    while (pos < len && s[pos] == ' ') {
        pos++;
    }
    return pos;
}

static void fdlg_word_bounds(const char *s, int len, int pos, int *lo, int *hi)
{
    if (len <= 0) {
        *lo = *hi = 0;
        return;
    }

    if (pos >= len) {
        pos = len - 1;
    }

    if (pos < 0) {
        pos = 0;
    }

    int a = pos, b = pos;

    if (fdlg_word_ch(s[pos])) {
        while (a > 0 && fdlg_word_ch(s[a - 1])) {
            a--;
        }
        while (b < len && fdlg_word_ch(s[b])) {
            b++;
        }
    } else if (s[pos] == ' ') {
        while (a > 0 && s[a - 1] == ' ') {
            a--;
        }
        while (b < len && s[b] == ' ') {
            b++;
        }
    } else {
        while (a > 0 && !fdlg_word_ch(s[a - 1]) && s[a - 1] != ' ') {
            a--;
        }
        while (b < len && !fdlg_word_ch(s[b]) && s[b] != ' ') {
            b++;
        }
    }

    *lo = a;
    *hi = b;
}

static int fdlg_name_del_sel(FileDlg *d)
{
    if (d->name_cur == d->name_anchor) {
        return 0;
    }

    int a = d->name_cur < d->name_anchor ? d->name_cur : d->name_anchor;
    int b = d->name_cur < d->name_anchor ? d->name_anchor : d->name_cur;
    memmove(d->name + a, d->name + b, (usize)(d->name_len - b + 1));
    d->name_len -= (b - a);
    d->name_cur = d->name_anchor = a;
    return 1;
}

static int fdlg_name_pos_from_x(const FileDlg *d, i32 mx)
{
    i32 target = mx - (d->r_edit.x0 + 8) + d->name_scroll;
    if (target <= 0 || d->name_len <= 0) {
        return 0;
    }

    i32 prev = 0;
    for (int i = 1; i <= d->name_len; i++) {
        i32 w = gfx_text_w(&font_ui, d->name, i);
        if (w >= target) {
            return (target - prev < w - target) ? i - 1 : i;
        }

        prev = w;
    }
    return d->name_len;
}

static void fdlg_name_insert(FileDlg *d, const char *s, int n)
{
    if (n <= 0) {
        return;
    }

    fdlg_name_del_sel(d);
    for (int i = 0; i < n && d->name_len + 1 < (int)sizeof d->name; i++) {
        u8 c = (u8)s[i];
        if (c == '\r' || c == '\n') {
            break;
        }

        if (c < 32 || c >= 127) {
            continue;
        }

        memmove(d->name + d->name_cur + 1, d->name + d->name_cur,
                (usize)(d->name_len - d->name_cur + 1));
        d->name[d->name_cur++] = (char)c;
        d->name_len++;
    }
    d->name_anchor = d->name_cur;
}

static void fdlg_event(Window *w, const WmEvent *e)
{
    FileDlg *d = (FileDlg *)w->user;
    if (!d) {
        return;
    }

    if (e->type == WE_DESTROY) {
        d->w = NULL;

        if (!d->done) {
            d->ok = 0;
            d->done = 1;
            d->used = 0;
            sched_wake(d);
        }

        return;
    }

    if (d->done || d->confirming) {
        return;
    }

    switch (e->type) {
    case WE_MOUSE_MOVE: {
        if (d->name_drag) {
            if (!(e->buttons & 1u)) {
                d->name_drag = 0;
                break;
            }

            int pos = fdlg_name_pos_from_x(d, e->x);
            if (pos != d->name_cur) {
                d->name_cur = pos;
                fdlg_draw(d);
            }

            break;
        }

        Rect sb_tr, sb_th;

        int has_sb = fdlg_sb_rect(d, &sb_tr, &sb_th);
        if (d->sb_drag && has_sb) {
            if (!(e->buttons & 1u)) {
                d->sb_drag = 0;
                fdlg_draw(d);
                break;
            }

            int vis = fdlg_vis_rows(d);
            int max_sc = d->nent - vis;

            i32 span = (sb_tr.y1 - sb_tr.y0) - (sb_th.y1 - sb_th.y0);
            if (span > 0 && max_sc > 0) {
                i32 ny = e->y - d->sb_drag_off - sb_tr.y0;

                int ns = (int)((i64)ny * max_sc / span);
                if (ns < 0) {
                    ns = 0;
                }

                if (ns > max_sc) {
                    ns = max_sc;
                }

                if (ns != d->scroll) {
                    d->scroll = ns;
                    fdlg_draw(d);
                }
            }

            break;
        }

        Rect sb_hit =
            has_sb ? rect(sb_tr.x0 - 2, sb_tr.y0, sb_tr.x1 + 2, sb_tr.y1) : rect(0, 0, 0, 0);
        int hb = rect_has(d->r_up, e->x, e->y)              ? 1
                 : rect_has(d->r_ok, e->x, e->y)            ? 2
                 : rect_has(d->r_cancel, e->x, e->y)        ? 3
                 : (has_sb && rect_has(sb_hit, e->x, e->y)) ? 4
                                                            : 0;
        int hp = -1;
        for (int i = 0; i < d->npl; i++) {
            if (rect_has(d->pl[i].r, e->x, e->y)) {
                hp = i;
                break;
            }
        }
        int hr = -1;

        if (rect_has(d->r_list, e->x, e->y) && hb != 4) {
            int row = (e->y - d->r_list.y0 - 2) / FDLG_ROW_H;
            if (row >= 0 && d->scroll + row < d->nent) {
                hr = d->scroll + row;
            }
        }

        if (hb != d->hover_btn || hp != d->hover_pl || hr != d->hover_row) {
            d->hover_btn = hb;
            d->hover_pl = hp;
            d->hover_row = hr;
            fdlg_draw(d);
        }

        break;
    }
    case WE_MOUSE_UP:
        if (e->button == 0 && (d->sb_drag || d->name_drag)) {
            d->sb_drag = 0;
            d->name_drag = 0;
            fdlg_draw(d);
        }

        break;
    case WE_MOUSE_LEAVE:
        if (!d->sb_drag && (d->hover_btn || d->hover_pl >= 0 || d->hover_row >= 0)) {
            d->hover_btn = 0;
            d->hover_pl = -1;
            d->hover_row = -1;
            fdlg_draw(d);
        }

        break;
    case WE_MOUSE_WHEEL:
        d->scroll -= e->button * 3;
        fdlg_clamp_scroll(d);
        fdlg_draw(d);
        break;
    case WE_MOUSE_DOWN:
        if (e->button != 0) {
            break;
        }

        if (rect_has(d->r_up, e->x, e->y)) {
            char up[VFS_PATH];
            fdlg_parent(d->cur_dir, up, sizeof up);
            fdlg_request_nav(d, up);
            break;
        }

        if (rect_has(d->r_ok, e->x, e->y)) {
            fdlg_request_ok(d);
            break;
        }

        if (rect_has(d->r_cancel, e->x, e->y)) {
            fdlg_cancel(d);
            break;
        }

        for (int i = 0; i < d->npl; i++) {
            if (rect_has(d->pl[i].r, e->x, e->y)) {
                fdlg_request_nav(d, d->pl[i].path);
                return;
            }
        }
        {
            Rect sb_tr, sb_th;

            if (fdlg_sb_rect(d, &sb_tr, &sb_th) && e->x >= sb_tr.x0 - 2 && e->x <= sb_tr.x1 + 2 &&
                e->y >= sb_tr.y0 && e->y <= sb_tr.y1) {
                if (e->y >= sb_th.y0 && e->y <= sb_th.y1) {
                    d->sb_drag = 1;
                    d->sb_drag_off = e->y - sb_th.y0;
                } else {
                    int vis = fdlg_vis_rows(d);
                    d->scroll += (e->y < sb_th.y0) ? -vis : vis;
                    fdlg_clamp_scroll(d);
                }

                fdlg_draw(d);
                break;
            }
        }

        if (rect_has(d->r_list, e->x, e->y)) {
            int row = (e->y - d->r_list.y0 - 2) / FDLG_ROW_H;
            if (row >= 0 && d->scroll + row < d->nent) {
                int idx = d->scroll + row;
                u64 now = time_us();
                int dbl = (idx == d->last_click_row && now - d->last_click_us < 450000ull);
                d->last_click_row = idx;
                d->last_click_us = now;
                d->sel = idx;

                if (d->ent[idx].is_dir) {
                    if (dbl) {
                        char sub[VFS_PATH];
                        fdlg_join(d->cur_dir, d->ent[idx].name, sub, sizeof sub);
                        fdlg_request_nav(d, sub);
                    } else if (d->mode == 2) {
                        fdlg_set_name(d, d->ent[idx].name);
                        fdlg_draw(d);
                    } else {
                        fdlg_draw(d);
                    }
                } else {
                    fdlg_set_name(d, d->ent[idx].name);
                    fdlg_draw(d);

                    if (dbl) {
                        fdlg_request_ok(d);
                    }
                }
            }
        } else if (rect_has(d->r_edit, e->x, e->y)) {
            int pos = fdlg_name_pos_from_x(d, e->x);
            int shift = (e->mods & MOD_SHIFT) != 0;

            u64 now = time_us();
            if (!shift && now - d->name_click_us < 450000ull && pos >= d->name_click_pos - 1 &&
                pos <= d->name_click_pos + 1) {
                d->name_click_cnt = (d->name_click_cnt % 3) + 1;
            } else {
                d->name_click_cnt = 1;
            }

            d->name_click_us = now;
            d->name_click_pos = pos;

            if (d->name_click_cnt == 2) {
                int lo, hi;
                fdlg_word_bounds(d->name, d->name_len, pos, &lo, &hi);
                d->name_anchor = lo;
                d->name_cur = hi;
                d->name_drag = 0;
            } else if (d->name_click_cnt == 3) {
                d->name_anchor = 0;
                d->name_cur = d->name_len;
                d->name_drag = 0;
            } else {
                d->name_cur = pos;

                if (!shift) {
                    d->name_anchor = pos;
                }

                d->name_drag = 1;
            }

            fdlg_draw(d);
        }

        break;
    case WE_KEY: {
        if (!e->down) {
            break;
        }

        int shift = (e->mods & MOD_SHIFT) != 0;
        int ctrl = (e->mods & MOD_CTRL) != 0;

        if (e->vk == 0x1B) {
            fdlg_cancel(d);
            break;
        } /* Escape */

        if (e->vk == 0x0D) {
            fdlg_request_ok(d);
            break;
        } /* Enter */

        if (ctrl && (e->vk == 'A' || e->vk == 'a')) {
            d->name_anchor = 0;
            d->name_cur = d->name_len;
            fdlg_draw(d);
            break;
        }

        if ((ctrl && (e->vk == 'C' || e->vk == 'c' || e->vk == 0x2D)) ||
            (ctrl && (e->vk == 'X' || e->vk == 'x')) || (shift && e->vk == 0x2E)) {
            int is_cut = (e->vk == 'X' || e->vk == 'x' || e->vk == 0x2E);

            if (d->name_cur != d->name_anchor) {
                int lo = d->name_cur < d->name_anchor ? d->name_cur : d->name_anchor;
                int hi = d->name_cur < d->name_anchor ? d->name_anchor : d->name_cur;
                clip_set_text(d->name + lo, (u32)(hi - lo));

                if (is_cut) {
                    fdlg_name_del_sel(d);
                    fdlg_draw(d);
                }
            }

            break;
        }

        if ((ctrl && (e->vk == 'V' || e->vk == 'v')) || (shift && e->vk == 0x2D)) {
            char pbuf[256];

            u32 pn = clip_get_text(pbuf, (u32)sizeof pbuf);
            if (pn > 0) {
                fdlg_name_insert(d, pbuf, (int)pn);
                fdlg_draw(d);
            }

            break;
        }

        if (e->vk == 0x08) { /* Backspace */
            if (!fdlg_name_del_sel(d) && d->name_cur > 0) {
                int target = ctrl ? fdlg_word_left(d->name, d->name_cur) : (d->name_cur - 1);
                memmove(d->name + target, d->name + d->name_cur,
                        (usize)(d->name_len - d->name_cur + 1));
                d->name_len -= (d->name_cur - target);
                d->name_cur = d->name_anchor = target;
            }

            fdlg_draw(d);
            break;
        }

        if (e->vk == 0x2E) { /* Delete */
            if (!fdlg_name_del_sel(d) && d->name_cur < d->name_len) {
                int target =
                    ctrl ? fdlg_word_right(d->name, d->name_len, d->name_cur) : (d->name_cur + 1);
                memmove(d->name + d->name_cur, d->name + target, (usize)(d->name_len - target + 1));
                d->name_len -= (target - d->name_cur);
                d->name_anchor = d->name_cur;
            }

            fdlg_draw(d);
            break;
        }

        if (e->vk == 0x25) { /* Left */
            if (!shift && !ctrl && d->name_cur != d->name_anchor) {
                int lo = d->name_cur < d->name_anchor ? d->name_cur : d->name_anchor;
                d->name_cur = d->name_anchor = lo;
            } else {
                d->name_cur = ctrl ? fdlg_word_left(d->name, d->name_cur)
                                   : (d->name_cur > 0 ? d->name_cur - 1 : 0);

                if (!shift) {
                    d->name_anchor = d->name_cur;
                }
            }

            fdlg_draw(d);
            break;
        }

        if (e->vk == 0x27) { /* Right */
            if (!shift && !ctrl && d->name_cur != d->name_anchor) {
                int hi = d->name_cur < d->name_anchor ? d->name_anchor : d->name_cur;
                d->name_cur = d->name_anchor = hi;
            } else {
                d->name_cur = ctrl ? fdlg_word_right(d->name, d->name_len, d->name_cur)
                                   : (d->name_cur < d->name_len ? d->name_cur + 1 : d->name_len);

                if (!shift) {
                    d->name_anchor = d->name_cur;
                }
            }

            fdlg_draw(d);
            break;
        }

        if (e->vk == 0x24) {
            d->name_cur = 0;

            if (!shift) {
                d->name_anchor = 0;
            }

            fdlg_draw(d);
            break;
        }

        if (e->vk == 0x23) {
            d->name_cur = d->name_len;

            if (!shift) {
                d->name_anchor = d->name_len;
            }

            fdlg_draw(d);
            break;
        }

        if (e->vk == 0x21 || e->vk == 0x22) { /* PgUp / PgDn in list */
            int vis = fdlg_vis_rows(d);
            d->scroll += (e->vk == 0x22 ? vis : -vis);
            fdlg_clamp_scroll(d);
            fdlg_draw(d);
            break;
        }

        if (e->vk == 0x26 || e->vk == 0x28) { /* Up / Down in list */
            if (d->nent > 0) {
                d->sel += (e->vk == 0x28 ? 1 : -1);

                if (d->sel < 0) {
                    d->sel = 0;
                }

                if (d->sel >= d->nent) {
                    d->sel = d->nent - 1;
                }

                if (d->sel < d->scroll) {
                    d->scroll = d->sel;
                }

                int vis = fdlg_vis_rows(d);
                if (d->sel >= d->scroll + vis) {
                    d->scroll = d->sel - vis + 1;
                }

                if (!d->ent[d->sel].is_dir || d->mode == 2) {
                    fdlg_set_name(d, d->ent[d->sel].name);
                }

                fdlg_draw(d);
            }

            break;
        }

        if (e->ch >= 32 && e->ch < 127 && !(e->mods & (MOD_CTRL | MOD_ALT))) {
            char ch = (char)e->ch;
            fdlg_name_insert(d, &ch, 1);
            fdlg_draw(d);
        }

        break;
    }
    case WE_CLOSE: fdlg_cancel(d); break;
    }
}

/* Validate & complete confirmation on the calling thread (safe to call vfs_stat). */
static void fdlg_do_confirm(FileDlg *d)
{
    char cand[VFS_PATH];

    if (d->mode == 2) { /* Pick folder */
        if (d->name[0]) {
            if (d->name[0] && d->name[1] == ':') {
                kstrlcpy(cand, d->name, sizeof cand);
            } else {
                fdlg_join(d->cur_dir, d->name, cand, sizeof cand);
            }
        } else {
            kstrlcpy(cand, d->cur_dir, sizeof cand);
        }

        FsStat st;

        if (vfs_stat(cand, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
            kstrlcpy(d->result, cand, sizeof d->result);
            d->ok = 1;
            d->done = 1;
        }

        return;
    }

    /* If a directory row is highlighted in Open mode and user didn't type a file, enter it. */
    if (!d->name[0] && d->sel >= 0 && d->sel < d->nent && d->ent[d->sel].is_dir) {
        char sub[VFS_PATH];
        fdlg_join(d->cur_dir, d->ent[d->sel].name, sub, sizeof sub);
        kstrlcpy(d->nav_dir, sub, sizeof d->nav_dir);
        fdlg_scan_dir(d);
        fdlg_draw(d);
        return;
    }

    if (!d->name[0]) {
        return;
    }

    if (d->name[1] == ':') {
        kstrlcpy(cand, d->name, sizeof cand);
    } else {
        fdlg_join(d->cur_dir, d->name, cand, sizeof cand);
    }

    FsStat st;

    if (vfs_stat(cand, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
        kstrlcpy(d->nav_dir, cand, sizeof d->nav_dir);

        if (d->mode == 0) {
            fdlg_set_name(d, "");
        }

        fdlg_scan_dir(d);
        fdlg_draw(d);
        return;
    }

    if (d->mode == 1 && d->def_ext[0]) { /* Save: append default extension if missing */
        const char *leaf = cand;
        for (const char *p = cand; *p; p++) {
            if (*p == '\\' || *p == '/') {
                leaf = p + 1;
            }
        }
        int has_dot = 0;
        for (const char *p = leaf; *p; p++) {
            if (*p == '.') {
                has_dot = 1;
                break;
            }
        }

        if (!has_dot) {
            usize cl = kstrlen(cand);

            const char *ext = d->def_ext[0] == '.' ? d->def_ext + 1 : d->def_ext;
            if (cl + 1 + kstrlen(ext) + 1 < sizeof cand) {
                ksnprintf(cand + cl, sizeof cand - cl, ".%s", ext);
            }
        }
    }

    if (d->mode == 0 && vfs_stat(cand, &st) != FS_OK) {
        return; /* Open requires existing file */
    }

    if (d->mode == 1 && d->overwrite_prompt && vfs_stat(cand, &st) == FS_OK &&
        !(st.attr & FS_ATTR_DIR)) {
        char msg[VFS_PATH + 64];
        ksnprintf(msg, sizeof msg, "%s already exists.\nDo you want to replace it?", cand);
        d->confirming = 1;
        int ans = gui_msgbox("Confirm Save As", msg, MB_YESNO, d->owner);
        d->confirming = 0;
        d->confirm_pending = 0;

        if (!d->w || d->done) {
            return;
        }

        if (ans != IDYES) {
            wm_focus(d->w);
            return;
        }
    }

    kstrlcpy(d->result, cand, sizeof d->result);
    d->ok = 1;
    d->done = 1;
}

int gui_filedlg(const char *title, int mode, const char *dir_in, const char *name_in,
                const char *def_ext, struct Process *owner, char *out_path, usize out_cap)
{
    if (!g_gui || !out_path || !out_cap) {
        return 0;
    }

    FileDlg *d = NULL;
    for (int i = 0; i < UI_FILEDLGS && !d; i++) {
        if (!s_fdlg[i].used) {
            d = &s_fdlg[i];
        }
    }

    if (!d) {
        return 0;
    }

    memset(d, 0, sizeof *d);
    d->used = 1;
    d->serial = ++g_ui_dialog_serial;
    d->owner = owner;
    d->overwrite_prompt = (mode & GUI_FILEDLG_OVERWRITE_PROMPT) != 0;
    mode &= ~GUI_FILEDLG_OVERWRITE_PROMPT;
    d->mode = mode;
    d->sel = -1;
    d->hover_row = -1;
    d->hover_pl = -1;
    d->last_click_row = -1;

    if (def_ext) {
        kstrlcpy(d->def_ext, def_ext, sizeof d->def_ext);
    }

    /* Resolve starting folder (prefer dir_in, else C:\Home\Downloads or C:\Home or C:\ or X:\). */
    FsStat st;

    if (dir_in && dir_in[0] && vfs_stat(dir_in, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
        kstrlcpy(d->nav_dir, dir_in, sizeof d->nav_dir);
    } else if (fs_mounted()) {
        if (vfs_stat("C:\\Home\\Downloads", &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
            kstrlcpy(d->nav_dir, "C:\\Home\\Downloads", sizeof d->nav_dir);
        } else if (vfs_stat("C:\\Home", &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
            kstrlcpy(d->nav_dir, "C:\\Home", sizeof d->nav_dir);
        } else {
            kstrlcpy(d->nav_dir, "C:\\", sizeof d->nav_dir);
        }
    } else {
        kstrlcpy(d->nav_dir, "C:\\", sizeof d->nav_dir);
    }

    fdlg_set_name(d, name_in);

    if (mode == 1 && d->name_len > 0) {
        d->name_anchor = 0;
        d->name_cur = d->name_len;
    }

    fdlg_scan_places(d);
    fdlg_scan_dir(d);

    const char *cap = (title && title[0])
                          ? title
                          : (mode == 1 ? "Save File" : (mode == 2 ? "Select Folder" : "Open File"));

    d->w = wm_create(cap, (g_scr_w - FDLG_W) / 2, (g_scr_h - FDLG_H) / 2 - 20, FDLG_W, FDLG_H,
                     WF_DECOR, fdlg_event, d, owner);
    if (!d->w) {
        d->used = 0;
        return 0;
    }

    fdlg_draw(d);
    wm_show(d->w, 1);
    wm_focus(d->w);

    while (!d->done) {
        if (d->nav_pending) {
            d->nav_pending = 0;
            fdlg_scan_dir(d);
            fdlg_draw(d);
        }

        if (d->confirm_pending) {
            d->confirm_pending = 0;
            fdlg_do_confirm(d);
        }

        if (!d->done) {
            sched_block(d, 0);
        }
    }

    if (d->w) {
        Window *w = d->w;
        d->w = NULL;
        wm_destroy(w);
    }

    int ok = d->ok;
    if (ok) {
        kstrlcpy(out_path, d->result, out_cap);
    }

    d->used = 0;
    return ok;
}

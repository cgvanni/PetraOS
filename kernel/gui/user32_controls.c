/* user32_controls.c -- user32.dll: the standard controls (button, static, edit, list box, combo
 * box).
 *
 * Known gaps:
 *   - COMBOBOX / ComboBoxEx32 with CBS_DROPDOWNLIST stores strings, selection,
 *     and item data via CB_* messages, displays the selected item inline, and
 *     changes selection via click cycling or Up/Down keys without a popup
 *     dropdown list.
 *   - COMBOBOX / ComboBoxEx32 with CBS_DROPDOWN or CBS_SIMPLE (created via
 *     CreateWindowEx or a dialog template) uses the built-in EDIT control for
 *     text entry and does not support CB_* list items or a dropdown list.
 */
#include "gui32_int.h"

#define WM_HSCROLL 0x114
#define WM_VSCROLL 0x115
#define WM_CUT     0x300
#define WM_COPY    0x301
#define WM_PASTE   0x302
#define WM_CLEAR   0x303
#define WS_BORDER  0x00800000u

/* COLOR_* 0..30, a light theme for client areas. */
const u32 g_syscolor[31] = {
    0xCCD0DA, C_BASE,   C_MANTLE, C_SURFACE0, 0xE6E9EF,   0xEFF1F5, C_OVERLAY0, 0x000000,
    0x000000, C_TEXT,   0xBCC0CC, 0xBCC0CC,   0x9CA0B0,   0x1E66F5, 0xFFFFFF,   0xE6E9EF,
    0x9CA0B0, 0x6C6F85, 0x000000, C_OVERLAY0, 0xFFFFFF,   0x5C5F77, 0xDCE0E8,   0x000000,
    0xFFFFE1, 0x000000, 0x1E66F5, C_MANTLE,   C_SURFACE0, 0x1E66F5, 0xE6E9EF};

/* ------------------------------------------- Built-in Standard Controls */

static void notify_parent(Win *w, u32 code)
{
    Win *par = w->parent ? win_mine(w->parent) : NULL;
    if (!par) {
        return;
    }

    u64 wp = (w->ctrl_id & 0xFFFFu) | ((u64)(code & 0xFFFFu) << 16);
    win_call_proc(par, WM_COMMAND, wp, hwnd_of(w), 1);
}

/* --- EDIT helpers --- */

static void edit_del_range(EditState *es, u32 a, u32 b)
{
    if (a > b) {
        u32 t = a;
        a = b;
        b = t;
    }

    if (b > es->len) {
        b = es->len;
    }

    if (a >= b) {
        return;
    }

    memmove(es->buf + a, es->buf + b, (usize)(es->len - b) + 1);
    es->len -= (b - a);
    es->caret = es->sel_start = es->sel_end = a;
}

static void edit_insert_str(EditState *es, const char *s, u32 n)
{
    if (es->sel_start != es->sel_end) {
        edit_del_range(es, es->sel_start, es->sel_end);
    }

    if (es->len >= EDIT_CAP) {
        return;
    }

    if (n > EDIT_CAP - es->len) {
        n = EDIT_CAP - es->len;
    }

    if (!n) {
        return;
    }

    if (es->caret > es->len) {
        es->caret = es->len;
    }

    memmove(es->buf + es->caret + n, es->buf + es->caret, (usize)(es->len - es->caret) + 1);
    memcpy(es->buf + es->caret, s, n);
    es->len += n;
    es->caret += n;
    es->sel_start = es->sel_end = es->caret;
    es->modified = 1;
}

static u32 edit_line_count(const EditState *es)
{
    u32 n = 1;
    for (u32 i = 0; i < es->len; i++) {
        if (es->buf[i] == '\n') {
            n++;
        }
    }
    return n;
}

static i32 edit_line_index(const EditState *es, i32 line)
{
    if (line < 0) {
        u32 p = es->caret > es->len ? es->len : es->caret;
        while (p > 0 && es->buf[p - 1] != '\n') {
            p--;
        }
        return (i32)p;
    }

    i32 cur = 0;
    for (u32 i = 0; i <= es->len; i++) {
        if (cur == line) {
            return (i32)i;
        }

        if (i < es->len && es->buf[i] == '\n') {
            cur++;
        }
    }
    return -1;
}

static u32 edit_line_len(const EditState *es, i32 idx)
{
    u32 pos = idx < 0 ? (es->caret > es->len ? es->len : es->caret) : (u32)idx;
    if (pos > es->len) {
        pos = es->len;
    }

    u32 s = pos;
    while (s > 0 && es->buf[s - 1] != '\n') {
        s--;
    }
    u32 e = pos;
    while (e < es->len && es->buf[e] != '\n' && es->buf[e] != '\r') {
        e++;
    }
    return e - s;
}

static void edit_ensure_caret(EditState *es, const Win *w)
{
    Rect cr = win_client(w);

    i32 vis_rows = (cr.y1 - 6) / font_mono.height;
    if (vis_rows < 1) {
        vis_rows = 1;
    }

    i32 row = 0;
    for (u32 i = 0; i < es->caret && i < es->len; i++) {
        if (es->buf[i] == '\n') {
            row++;
        }
    }

    if (row < es->scroll_y) {
        es->scroll_y = row;
    }

    if (row >= es->scroll_y + vis_rows) {
        es->scroll_y = row - vis_rows + 1;
    }

    if (es->scroll_y < 0) {
        es->scroll_y = 0;
    }
}

static void edit_paint(Win *w, u64 hdc)
{
    Target t;
    DC *dc = draw_dc(hdc, &t);

    EditState *es = (EditState *)w->ctrl_pages;
    if (!dc || !es) {
        return;
    }

    Rect cr = win_client(w);
    Rect r = rect_move(cr, t.ox, t.oy);
    GuiProc *gp = gp_cur();
    int focused = (gp && gp->focus_hwnd == hwnd_of(w));
    u32 bg = (w->disabled || es->readonly) ? 0xE6E9EF : 0xFFFFFF;
    u32 bd = focused ? 0x1E66F5 : C_OVERLAY0;
    gfx_fill(&t.s, &t.clip, r, bg);
    gfx_frame(&t.s, &t.clip, r, bd);

    Rect inner = rect_and(t.clip, rect(r.x0 + 3, r.y0 + 3, r.x1 - 3, r.y1 - 3));
    if (rect_empty(inner)) {
        damage(&t, r);
        return;
    }

    const Font *f = &font_mono;
    int pass = win_is_password_edit(w);
    u32 s0 = es->sel_start < es->sel_end ? es->sel_start : es->sel_end;
    u32 s1 = es->sel_start < es->sel_end ? es->sel_end : es->sel_start;
    i32 row = 0, col = 0;
    i32 caret_x = inner.x0, caret_y = inner.y0;
    int have_caret = 0;
    for (u32 i = 0; i <= es->len; i++) {
        i32 px = inner.x0 + col * f->advance;
        i32 py = inner.y0 + (row - es->scroll_y) * f->height;

        if (i == es->caret) {
            caret_x = px;
            caret_y = py;
            have_caret = 1;
        }

        if (i == es->len) {
            break;
        }

        char c = es->buf[i];
        if (c == '\r') {
            continue;
        }

        if (c == '\n') {
            row++;
            col = 0;
            continue;
        }

        if (row >= es->scroll_y && py < inner.y1 && px < inner.x1) {
            char dc_ch = pass ? '*' : (c == '\t' ? ' ' : c);
            int sel = (i >= s0 && i < s1);
            u32 fg = w->disabled ? C_OVERLAY0 : (sel ? 0xFFFFFF : 0x000000);
            i64 cbg = sel ? 0x1E66F5 : -1;
            gfx_text(&t.s, &inner, px, py, f, &dc_ch, 1, fg, cbg);
        }

        col += (c == '\t') ? 4 : 1;
    }

    if (focused && have_caret && !es->readonly && caret_y >= inner.y0 && caret_y < inner.y1) {
        gfx_fill(&t.s, &inner, rect_wh(caret_x, caret_y, 2, f->height), 0x000000);
    }

    damage(&t, r);
}

static u64 ctrl_edit_proc(Win *w, u32 msg, u64 wp, u64 lp, int wide)
{
    EditState *es = (EditState *)w->ctrl_pages;
    if (!es) {
        return 0;
    }

    u64 h = hwnd_of(w);
    switch (msg) {
    case WM_PAINT: {
        Rect rc;
        int ne;

        u64 hdc = paint_begin(w, &rc, &ne);
        if (hdc) {
            edit_paint(w, hdc);
            dc_release(hdc, 0);
        }

        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SETTEXT: return win_set_text_buf(w, lp, wide);
    case WM_GETTEXT: return win_get_text_buf(w, lp, (i32)wp, wide);
    case WM_GETTEXTLENGTH: return es->len;
    case WM_LBUTTONDOWN: {
        u64 sf[1] = {h};
        SetFocus(sf);
        i32 mx = (i32)(i16)(lp & 0xFFFFu), my = (i32)(i16)(lp >> 16);
        i32 target_row = es->scroll_y + (my > 3 ? (my - 3) / font_mono.height : 0);
        i32 target_col = mx > 3 ? (mx - 3 + font_mono.advance / 2) / font_mono.advance : 0;

        if (target_row < 0) {
            target_row = 0;
        }

        if (target_col < 0) {
            target_col = 0;
        }

        i32 row = 0, col = 0;
        u32 pos = es->len;
        for (u32 i = 0; i <= es->len; i++) {
            if (row == target_row && col >= target_col) {
                pos = i;
                break;
            }

            if (i == es->len) {
                pos = es->len;
                break;
            }

            if (es->buf[i] == '\r') {
                continue;
            }

            if (es->buf[i] == '\n') {
                if (row == target_row) {
                    pos = i;
                    break;
                }

                row++;
                col = 0;
            } else {
                col += (es->buf[i] == '\t') ? 4 : 1;
            }
        }
        es->caret = es->sel_start = es->sel_end = pos;
        invalidate(w, win_client(w), 1);
        return 0;
    }
    case WM_CHAR: {
        u32 ch = (u32)wp;
        if (ch == 1) {
            es->sel_start = 0;
            es->sel_end = es->caret = es->len;
            invalidate(w, win_client(w), 1);
            return 0;
        } /* Ctrl+A */

        if (ch == 3) {
            return ctrl_edit_proc(w, WM_COPY, 0, 0, wide);
        }

        if (ch == 22) {
            return ctrl_edit_proc(w, WM_PASTE, 0, 0, wide);
        }

        if (ch == 24) {
            return ctrl_edit_proc(w, WM_CUT, 0, 0, wide);
        }

        if (es->readonly) {
            return 0;
        }

        if (ch == '\b') {
            if (es->sel_start != es->sel_end) {
                edit_del_range(es, es->sel_start, es->sel_end);
            } else if (es->caret > 0) {
                u32 del = (es->caret >= 2 && es->buf[es->caret - 1] == '\n' &&
                           es->buf[es->caret - 2] == '\r')
                              ? 2
                              : 1;
                edit_del_range(es, es->caret - del, es->caret);
            }

            es->modified = 1;
        } else if (ch == '\r') {
            if (!es->multiline) {
                return 0;
            }

            edit_insert_str(es, "\r\n", 2);
        } else if (ch == '\t' && es->multiline) {
            char c = '\t';
            edit_insert_str(es, &c, 1);
        } else if (ch >= 0x20 && ch < 0x100) {
            char c = (char)ch;
            edit_insert_str(es, &c, 1);
        } else {
            return 0;
        }

        edit_ensure_caret(es, w);
        invalidate(w, win_client(w), 1);
        notify_parent(w, EN_CHANGE);
        return 0;
    }
    case WM_KEYDOWN: {
        int shift = g_keydown[VK_SHIFT] != 0;
        u32 old_c = es->caret;
        switch ((u32)wp) {
        case VK_LEFT:
            if (es->caret > 0) {
                es->caret--;
            }

            break;
        case VK_RIGHT:
            if (es->caret < es->len) {
                es->caret++;
            }

            break;
        case VK_HOME:
            while (es->caret > 0 && es->buf[es->caret - 1] != '\n') {
                es->caret--;
            }
            break;
        case VK_END:
            while (es->caret < es->len && es->buf[es->caret] != '\n' &&
                   es->buf[es->caret] != '\r') {
                es->caret++;
            }
            break;
        case VK_UP: {
            u32 ls = es->caret;
            while (ls > 0 && es->buf[ls - 1] != '\n') {
                ls--;
            }
            u32 col = es->caret - ls;

            if (ls > 0) {
                u32 pe = ls - 1;
                if (pe > 0 && es->buf[pe - 1] == '\r') {
                    pe--;
                }

                u32 ps = pe;
                while (ps > 0 && es->buf[ps - 1] != '\n') {
                    ps--;
                }
                es->caret = ps + (col < pe - ps ? col : pe - ps);
            }

            break;
        }
        case VK_DOWN: {
            u32 ls = es->caret;
            while (ls > 0 && es->buf[ls - 1] != '\n') {
                ls--;
            }
            u32 col = es->caret - ls;
            u32 le = es->caret;
            while (le < es->len && es->buf[le] != '\n') {
                le++;
            }

            if (le < es->len) {
                u32 ns = le + 1, ne = ns;
                while (ne < es->len && es->buf[ne] != '\n' && es->buf[ne] != '\r') {
                    ne++;
                }
                es->caret = ns + (col < ne - ns ? col : ne - ns);
            }

            break;
        }
        case VK_DELETE:
            if (!es->readonly) {
                if (es->sel_start != es->sel_end) {
                    edit_del_range(es, es->sel_start, es->sel_end);
                } else if (es->caret < es->len) {
                    u32 del = (es->caret + 1 < es->len && es->buf[es->caret] == '\r' &&
                               es->buf[es->caret + 1] == '\n')
                                  ? 2
                                  : 1;
                    edit_del_range(es, es->caret, es->caret + del);
                }

                es->modified = 1;
                invalidate(w, win_client(w), 1);
                notify_parent(w, EN_CHANGE);
            }

            return 0;
        default: return 0;
        }

        if (shift) {
            es->sel_end = es->caret;
        } else {
            es->sel_start = es->sel_end = es->caret;
        }

        if (es->caret != old_c || shift) {
            edit_ensure_caret(es, w);
            invalidate(w, win_client(w), 1);
        }

        return 0;
    }
    case WM_COPY:
    case WM_CUT: {
        u32 a = es->sel_start < es->sel_end ? es->sel_start : es->sel_end;

        u32 b = es->sel_start < es->sel_end ? es->sel_end : es->sel_start;
        if (b > a) {
            clip_set_text(es->buf + a, b - a);

            if (msg == WM_CUT && !es->readonly) {
                edit_del_range(es, a, b);
                es->modified = 1;
                invalidate(w, win_client(w), 1);
                notify_parent(w, EN_CHANGE);
            }
        }

        return 0;
    }
    case WM_PASTE:
        if (!es->readonly && s_clip_has_text && s_clip_text_len > 0) {
            edit_insert_str(es, (const char *)s_clip_text, s_clip_text_len);
            edit_ensure_caret(es, w);
            invalidate(w, win_client(w), 1);
            notify_parent(w, EN_CHANGE);
        }

        return 0;
    case WM_CLEAR:
        if (!es->readonly && es->sel_start != es->sel_end) {
            edit_del_range(es, es->sel_start, es->sel_end);
            es->modified = 1;
            invalidate(w, win_client(w), 1);
            notify_parent(w, EN_CHANGE);
        }

        return 0;
    case EM_GETSEL: {
        u32 a = es->sel_start < es->sel_end ? es->sel_start : es->sel_end;
        u32 b = es->sel_start < es->sel_end ? es->sel_end : es->sel_start;

        if (wp && uok(wp, 4, 1)) {
            *(u32 *)wp = a;
        }

        if (lp && uok(lp, 4, 1)) {
            *(u32 *)lp = b;
        }

        return (a & 0xFFFFu) | ((u64)(b & 0xFFFFu) << 16);
    }
    case EM_SETSEL: {
        i32 s = (i32)wp, e = (i32)lp;
        if (s == -1) {
            es->sel_start = es->sel_end = es->caret;
        } else {
            if (s < 0) {
                s = 0;
            }

            if ((u32)s > es->len) {
                s = (i32)es->len;
            }

            if (e < 0 || (u32)e > es->len) {
                e = (i32)es->len;
            }

            es->sel_start = (u32)s;
            es->sel_end = es->caret = (u32)e;
        }

        edit_ensure_caret(es, w);
        invalidate(w, win_client(w), 1);
        return 0;
    }
    case EM_SCROLLCARET:
        edit_ensure_caret(es, w);
        invalidate(w, win_client(w), 1);
        return 1;
    case EM_GETMODIFY: return (u64)es->modified;
    case EM_SETMODIFY: es->modified = (u32)wp != 0; return 0;
    case EM_GETLINECOUNT: return edit_line_count(es);
    case EM_LINEINDEX: return (u64)(i64)edit_line_index(es, (i32)wp);
    case EM_LINELENGTH: return edit_line_len(es, (i32)wp);
    case EM_REPLACESEL: {
        char tmp[512];

        if (!lp) {
            return 0;
        }

        i64 k = w32_ucopy(lp, wide, tmp, sizeof tmp);
        if (k < 0) {
            k = sizeof tmp - 1;
        }

        edit_insert_str(es, tmp, (u32)k);
        edit_ensure_caret(es, w);
        invalidate(w, win_client(w), 1);
        notify_parent(w, EN_CHANGE);
        return 0;
    }
    case EM_GETLINE: {
        if (!lp || !uok(lp, 2, 0)) {
            return 0;
        }

        u16 maxc = *(const u16 *)lp;

        i32 off = edit_line_index(es, (i32)wp);
        if (off < 0 || !maxc) {
            return 0;
        }

        u32 llen = edit_line_len(es, off);
        if (llen > maxc) {
            llen = maxc;
        }

        if (!uok(lp, (u64)llen << wide, 1)) {
            return 0;
        }

        if (wide) {
            for (u32 i = 0; i < llen; i++) {
                ((u16 *)lp)[i] = (u8)es->buf[off + i];
            }
        } else {
            memcpy((void *)lp, es->buf + off, llen);
        }

        return llen;
    }
    case EM_SETREADONLY:
        es->readonly = (u32)wp != 0;
        if (es->readonly) {
            w->style |= ES_READONLY;
        } else {
            w->style &= ~ES_READONLY;
        }

        invalidate(w, win_client(w), 1);
        return 1;
    case EM_GETFIRSTVISIBLELINE: return (u64)(i64)es->scroll_y;
    case EM_LIMITTEXT:
    case EM_CANUNDO:
    case EM_EMPTYUNDOBUFFER: return 0;
    }
    u64 da[4] = {h, msg, wp, lp};
    return def_window_proc(da, wide);
}

static void button_paint(Win *w, u64 hdc)
{
    Target t;

    DC *dc = draw_dc(hdc, &t);
    if (!dc) {
        return;
    }

    Rect cr = win_client(w), r = rect_move(cr, t.ox, t.oy);
    u32 bs = w->style & 0xFu;
    GuiProc *gp = gp_cur();
    int focused = (gp && gp->focus_hwnd == hwnd_of(w));
    const Font *f = &font_mono;
    u32 fg = w->disabled ? C_OVERLAY0 : 0x000000;
    char lbl[128];
    int j = 0;
    for (int i = 0; w->text[i] && j < 127; i++) {
        if (w->text[i] == '&' && w->text[i + 1]) {
            i++;
        }

        lbl[j++] = w->text[i];
    }
    lbl[j] = 0;

    if (bs == BS_GROUPBOX) {
        i32 ty = r.y0 + f->height / 2;
        gfx_frame(&t.s, &t.clip, rect(r.x0, ty, r.x1, r.y1), 0x9CA0B0);

        if (j > 0) {
            i32 tw = j * f->advance + 8;
            gfx_fill(&t.s, &t.clip, rect_wh(r.x0 + 8, r.y0, tw, f->height),
                     g_syscolor[COLOR_BTNFACE]);
            gfx_text(&t.s, &t.clip, r.x0 + 12, r.y0, f, lbl, j, fg, -1);
        }
    } else if (bs == BS_CHECKBOX || bs == BS_AUTOCHECKBOX || bs == BS_RADIOBUTTON ||
               bs == BS_AUTORADIOBUTTON) {
        gfx_fill(&t.s, &t.clip, r, g_syscolor[COLOR_BTNFACE]);
        i32 by = r.y0 + (r.y1 - r.y0 - 13) / 2;
        Rect box = rect_wh(r.x0 + 2, by, 13, 13);

        if (bs == BS_RADIOBUTTON || bs == BS_AUTORADIOBUTTON) {
            gfx_ellipse(&t.s, &t.clip, box, 0xFFFFFF, 1, 0x5C5F77, 1);

            if (w->btn_check == BST_CHECKED) {
                gfx_ellipse(&t.s, &t.clip, rect_grow(box, -4), 0x1E66F5, 1, 0, 0);
            }
        } else {
            gfx_fill(&t.s, &t.clip, box, 0xFFFFFF);
            gfx_frame(&t.s, &t.clip, box, 0x5C5F77);

            if (w->btn_check == BST_CHECKED) {
                gfx_line(&t.s, &t.clip, box.x0 + 3, box.y0 + 6, box.x0 + 5, box.y0 + 9, 2,
                         0x1E66F5);
                gfx_line(&t.s, &t.clip, box.x0 + 5, box.y0 + 9, box.x0 + 10, box.y0 + 3, 2,
                         0x1E66F5);
            }
        }

        gfx_text(&t.s, &t.clip, r.x0 + 20, r.y0 + (r.y1 - r.y0 - f->height) / 2, f, lbl, j, fg, -1);
    } else { /* PUSHBUTTON / DEFPUSHBUTTON */
        u32 face = w->btn_pressed ? 0xBCC0CC : 0xDCE0E8;
        u32 hi = w->btn_pressed ? 0x5C5F77 : 0xFFFFFF;
        u32 lo = w->btn_pressed ? 0xFFFFFF : 0x5C5F77;
        gfx_fill(&t.s, &t.clip, r, face);
        gfx_fill(&t.s, &t.clip, rect(r.x0, r.y0, r.x1, r.y0 + 1), hi);
        gfx_fill(&t.s, &t.clip, rect(r.x0, r.y0, r.x0 + 1, r.y1), hi);
        gfx_fill(&t.s, &t.clip, rect(r.x0, r.y1 - 1, r.x1, r.y1), lo);
        gfx_fill(&t.s, &t.clip, rect(r.x1 - 1, r.y0, r.x1, r.y1), lo);

        if (bs == BS_DEFPUSHBUTTON || focused) {
            gfx_frame(&t.s, &t.clip, rect_grow(r, -1), 0x1E66F5);
        }

        i32 tw = j * f->advance;
        i32 tx = r.x0 + (r.x1 - r.x0 - tw) / 2 + (w->btn_pressed ? 1 : 0);
        i32 ty = r.y0 + (r.y1 - r.y0 - f->height) / 2 + (w->btn_pressed ? 1 : 0);
        gfx_text(&t.s, &t.clip, tx, ty, f, lbl, j, fg, -1);
    }

    damage(&t, r);
}

static void button_do_click(Win *w)
{
    u32 bs = w->style & 0xFu;
    if (bs == BS_AUTOCHECKBOX) {
        w->btn_check = w->btn_check ? 0 : BST_CHECKED;
    } else if (bs == BS_AUTORADIOBUTTON) {
        for (int i = 0; i < MAX_GUI_WIN; i++) {
            Win *s = &g_wins[i];
            if (s->used && s->is_child && s->parent == w->parent &&
                s->builtin_ctrl == CTRL_BUTTON && (s->style & 0xFu) == BS_AUTORADIOBUTTON &&
                s != w) {
                s->btn_check = 0;
                invalidate(s, win_client(s), 1);
            }
        }
        w->btn_check = BST_CHECKED;
    }

    invalidate(w, win_client(w), 1);
    notify_parent(w, BN_CLICKED);
}

static u64 ctrl_button_proc(Win *w, u32 msg, u64 wp, u64 lp, int wide)
{
    u64 h = hwnd_of(w);
    switch (msg) {
    case WM_PAINT: {
        Rect rc;
        int ne;

        u64 hdc = paint_begin(w, &rc, &ne);
        if (hdc) {
            button_paint(w, hdc);
            dc_release(hdc, 0);
        }

        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_LBUTTONDOWN: {
        u64 sf[1] = {h};
        SetFocus(sf);
        SetCapture(sf);
        w->btn_pressed = 1;
        invalidate(w, win_client(w), 1);
        return 0;
    }
    case WM_LBUTTONUP: {
        int was = w->btn_pressed;
        w->btn_pressed = 0;
        u64 rc_a[1] = {0};
        ReleaseCapture(rc_a);
        invalidate(w, win_client(w), 1);

        i32 mx = (i32)(i16)(lp & 0xFFFFu), my = (i32)(i16)(lp >> 16);
        if (was && rect_has(win_client(w), mx, my)) {
            button_do_click(w);
        }

        return 0;
    }
    case WM_KEYDOWN:
        if ((u32)wp == VK_SPACE) {
            button_do_click(w);
            return 0;
        }

        return 0;
    case BM_GETCHECK: return w->btn_check;
    case BM_SETCHECK:
        w->btn_check = (u32)wp;
        invalidate(w, win_client(w), 1);
        return 0;
    case BM_CLICK: button_do_click(w); return 0;
    }
    u64 da[4] = {h, msg, wp, lp};
    return def_window_proc(da, wide);
}

static u64 ctrl_static_proc(Win *w, u32 msg, u64 wp, u64 lp, int wide)
{
    u64 h = hwnd_of(w);

    if (msg == WM_PAINT) {
        Rect rc;
        int ne;

        u64 hdc = paint_begin(w, &rc, &ne);
        if (hdc) {
            Target t;

            if (draw_dc(hdc, &t)) {
                Rect cr = win_client(w), r = rect_move(cr, t.ox, t.oy);
                gfx_fill(&t.s, &t.clip, r, g_syscolor[COLOR_BTNFACE]);

                if (w->style & (WS_BORDER | SS_SUNKEN)) {
                    gfx_frame(&t.s, &t.clip, r, C_OVERLAY0);
                }

                u32 ss = w->style & 0x1Fu;
                u32 fmt = DT_WORDBREAK | (ss == SS_CENTER  ? DT_CENTER
                                          : ss == SS_RIGHT ? DT_RIGHT
                                                           : 0);
                const Font *f = &font_mono;
                i32 len = (i32)kstrlen(w->text), lw = len * f->advance;
                i32 x = (fmt & DT_CENTER)  ? r.x0 + (r.x1 - r.x0 - lw) / 2
                        : (fmt & DT_RIGHT) ? r.x1 - lw
                                           : r.x0 + 2;
                gfx_text(&t.s, &t.clip, x, r.y0 + 2, f, w->text, len,
                         w->disabled ? C_OVERLAY0 : 0x000000, -1);
                damage(&t, r);
            }

            dc_release(hdc, 0);
        }

        return 0;
    }

    if (msg == WM_ERASEBKGND) {
        return 1;
    }

    u64 da[4] = {h, msg, wp, lp};
    return def_window_proc(da, wide);
}

enum {
    LISTBOX_COLOR_BG = 0xFFFFFF,
    LISTBOX_COLOR_TEXT = 0x000000,
    LISTBOX_COLOR_SEL_BG = 0x1E66F5,
    LISTBOX_COLOR_SEL_TEXT = 0xFFFFFF,
    LISTBOX_BORDER_PAD = 2,
    LISTBOX_BORDER_VERTICAL = 4,
    COMBO_COLLAPSED_MIN_ROWS = 2,
    COMBO_TEXT_PAD_X = 2,
    COMBO_TEXT_PAD_Y = 1,
};

static int is_collapsed_combo(Win *w)
{
    if (!win_is_combo_class(w)) {
        return 0;
    }

    Rect client_rect = win_client(w);
    i32 collapsed_limit = font_mono.height * COMBO_COLLAPSED_MIN_ROWS + LISTBOX_BORDER_VERTICAL;
    return (client_rect.y1 - client_rect.y0) < collapsed_limit;
}

static u64 ctrl_listbox_proc(Win *w, u32 msg, u64 wp, u64 lp, int wide)
{
    ListState *ls = (ListState *)w->ctrl_pages;
    if (!ls) {
        return 0;
    }

    u64 h = hwnd_of(w);
    switch (msg) {
    case WM_PAINT: {
        Rect rc;
        int ne;

        u64 hdc = paint_begin(w, &rc, &ne);
        if (hdc) {
            Target t;

            if (draw_dc(hdc, &t)) {
                Rect client_rect = win_client(w);
                Rect frame_rect = rect_move(client_rect, t.ox, t.oy);
                gfx_fill(&t.s, &t.clip, frame_rect, LISTBOX_COLOR_BG);
                gfx_frame(&t.s, &t.clip, frame_rect, C_OVERLAY0);
                Rect inner = rect_and(t.clip, rect(frame_rect.x0 + LISTBOX_BORDER_PAD,
                                                   frame_rect.y0 + LISTBOX_BORDER_PAD,
                                                   frame_rect.x1 - LISTBOX_BORDER_PAD,
                                                   frame_rect.y1 - LISTBOX_BORDER_PAD));
                const Font *font = &font_mono;

                if (is_collapsed_combo(w)) {
                    if (ls->cursel >= 0 && (u32)ls->cursel < ls->count) {
                        gfx_text(&t.s, &inner, inner.x0 + COMBO_TEXT_PAD_X,
                                 inner.y0 + COMBO_TEXT_PAD_Y, font, ls->items[ls->cursel], -1,
                                 LISTBOX_COLOR_TEXT, -1);
                    }
                } else {
                    for (i32 item_index = ls->top_idx; item_index < (i32)ls->count; item_index++) {
                        i32 row_y = inner.y0 + (item_index - ls->top_idx) * font->height;
                        if (row_y >= inner.y1) {
                            break;
                        }

                        int is_selected = (item_index == ls->cursel);
                        if (is_selected) {
                            gfx_fill(&t.s, &inner,
                                     rect(inner.x0, row_y, inner.x1, row_y + font->height),
                                     LISTBOX_COLOR_SEL_BG);
                        }

                        gfx_text(&t.s, &inner, inner.x0 + COMBO_TEXT_PAD_X, row_y, font,
                                 ls->items[item_index], -1,
                                 is_selected ? LISTBOX_COLOR_SEL_TEXT : LISTBOX_COLOR_TEXT, -1);
                    }
                }

                damage(&t, frame_rect);
            }

            dc_release(hdc, 0);
        }

        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        u64 sf[1] = {h};
        SetFocus(sf);

        if (is_collapsed_combo(w)) {
            if (ls->count > 0) {
                ls->cursel = (ls->cursel < 0) ? 0 : (ls->cursel + 1) % (i32)ls->count;
                invalidate(w, win_client(w), 1);
                notify_parent(w, CBN_SELCHANGE);
            }

            return 0;
        }

        i32 my = (i32)(i16)(lp >> 16);

        i32 idx = ls->top_idx + (my > 2 ? (my - 2) / font_mono.height : 0);
        if (idx >= 0 && idx < (i32)ls->count) {
            ls->cursel = idx;
            invalidate(w, win_client(w), 1);
            notify_parent(w, msg == WM_LBUTTONDBLCLK ? LBN_DBLCLK : LBN_SELCHANGE);
        }

        return 0;
    }
    case WM_KEYDOWN: {
        if ((wp == VK_UP || wp == VK_DOWN) && ls->count > 0) {
            i32 next = ls->cursel;

            if (wp == VK_UP) {
                if (next > 0) {
                    next--;
                } else {
                    next = 0;
                }
            } else {
                if (next < 0) {
                    next = 0;
                } else if ((u32)(next + 1) < ls->count) {
                    next++;
                } else {
                    next = (i32)ls->count - 1;
                }
            }

            if (next != ls->cursel) {
                ls->cursel = next;
                Rect client_rect = win_client(w);

                i32 visible_rows =
                    (client_rect.y1 - client_rect.y0 - LISTBOX_BORDER_VERTICAL) / font_mono.height;
                if (visible_rows < 1) {
                    visible_rows = 1;
                }

                if (ls->cursel < ls->top_idx) {
                    ls->top_idx = ls->cursel;
                } else if (ls->cursel >= ls->top_idx + visible_rows) {
                    ls->top_idx = ls->cursel - visible_rows + 1;
                }

                invalidate(w, client_rect, 1);
                notify_parent(w, is_collapsed_combo(w) ? CBN_SELCHANGE : LBN_SELCHANGE);
            }

            return 0;
        }

        break;
    }
    case LB_ADDSTRING:
    case CB_ADDSTRING: {
        if (ls->count >= LIST_MAX || !lp) {
            return ~0ull;
        }

        if (w32_ucopy(lp, wide, ls->items[ls->count], sizeof ls->items[0]) == -1) {
            return ~0ull;
        }

        u32 idx = ls->count++;
        ls->data[idx] = 0;
        invalidate(w, win_client(w), 1);
        return idx;
    }
    case LB_INSERTSTRING:
    case CB_INSERTSTRING: {
        if (ls->count >= LIST_MAX || !lp) {
            return ~0ull;
        }

        i32 idx = (i32)wp;
        if (idx < 0 || (u32)idx > ls->count) {
            idx = (i32)ls->count;
        }

        if ((u32)idx < ls->count) {
            memmove(ls->items[idx + 1], ls->items[idx],
                    (usize)(ls->count - (u32)idx) * sizeof ls->items[0]);
            memmove(&ls->data[idx + 1], &ls->data[idx],
                    (usize)(ls->count - (u32)idx) * sizeof ls->data[0]);
        }

        if (w32_ucopy(lp, wide, ls->items[idx], sizeof ls->items[0]) == -1) {
            return ~0ull;
        }

        ls->data[idx] = 0;
        ls->count++;
        invalidate(w, win_client(w), 1);
        return (u64)idx;
    }
    case LB_DELETESTRING:
    case CB_DELETESTRING: {
        u32 idx = (u32)wp;
        if (idx >= ls->count) {
            return ~0ull;
        }

        if (idx + 1 < ls->count) {
            memmove(ls->items[idx], ls->items[idx + 1],
                    (usize)(ls->count - 1 - idx) * sizeof ls->items[0]);
            memmove(&ls->data[idx], &ls->data[idx + 1],
                    (usize)(ls->count - 1 - idx) * sizeof ls->data[0]);
        }

        ls->count--;

        if (ls->cursel == (i32)idx) {
            ls->cursel = -1;
        } else if (ls->cursel > (i32)idx) {
            ls->cursel--;
        }

        invalidate(w, win_client(w), 1);
        return ls->count;
    }
    case LB_RESETCONTENT:
    case CB_RESETCONTENT:
        ls->count = 0;
        ls->cursel = -1;
        ls->top_idx = 0;
        invalidate(w, win_client(w), 1);
        return 0;
    case LB_SETCURSEL:
    case CB_SETCURSEL: {
        i32 idx = (i32)wp;
        if (idx < 0) {
            ls->cursel = -1;
            invalidate(w, win_client(w), 1);
            return ~0ull;
        }

        if ((u32)idx >= ls->count) {
            return ~0ull;
        }

        ls->cursel = idx;
        invalidate(w, win_client(w), 1);
        return (u64)idx;
    }
    case LB_GETCURSEL:
    case CB_GETCURSEL: return (u64)(i64)ls->cursel;
    case LB_GETTEXT:
    case CB_GETLBTEXT: {
        u32 idx = (u32)wp;
        if (idx >= ls->count || !lp) {
            return ~0ull;
        }

        u64 n = kstrlen(ls->items[idx]);
        if (!uok(lp, (n + 1) << wide, 1)) {
            return ~0ull;
        }

        if (wide) {
            for (u64 i = 0; i < n; i++) {
                ((u16 *)lp)[i] = (u8)ls->items[idx][i];
            }
            ((u16 *)lp)[n] = 0;
        } else {
            memcpy((void *)lp, ls->items[idx], (usize)n + 1);
        }

        return n;
    }
    case LB_GETTEXTLEN:
    case CB_GETLBTEXTLEN: return (u32)wp < ls->count ? kstrlen(ls->items[(u32)wp]) : ~0ull;
    case LB_GETCOUNT:
    case CB_GETCOUNT: return ls->count;
    case LB_GETITEMDATA:
    case CB_GETITEMDATA: return (u32)wp < ls->count ? ls->data[(u32)wp] : ~0ull;
    case LB_SETITEMDATA:
    case CB_SETITEMDATA:
        if ((u32)wp >= ls->count) {
            return ~0ull;
        }

        ls->data[(u32)wp] = lp;
        return 0;
    case LB_FINDSTRING:
    case LB_FINDSTRINGEXACT:
    case CB_FINDSTRING:
    case CB_FINDSTRINGEXACT:
    case CB_SELECTSTRING: {
        char needle[64];

        if (!lp || w32_ucopy(lp, wide, needle, sizeof needle) == -1) {
            return ~0ull;
        }

        int exact = (msg == LB_FINDSTRINGEXACT || msg == CB_FINDSTRINGEXACT);
        usize needle_len = kstrlen(needle);
        u32 start = ((i32)wp < 0) ? 0u : ((u32)wp + 1u);

        for (u32 step = 0; step < ls->count; step++) {
            u32 item_index = (start + step) % ls->count;

            int match = exact ? (kstricmp(ls->items[item_index], needle) == 0)
                              : (kstrnicmp(ls->items[item_index], needle, needle_len) == 0);
            if (match) {
                if (msg == CB_SELECTSTRING) {
                    ls->cursel = (i32)item_index;
                    invalidate(w, win_client(w), 1);
                }

                return (u64)item_index;
            }
        }

        return ~0ull;
    }
    case LB_GETTOPINDEX: return (u64)(i64)ls->top_idx;
    case LB_SETTOPINDEX:
        if ((i32)wp >= 0 && (u32)wp < ls->count) {
            ls->top_idx = (i32)wp;
            invalidate(w, win_client(w), 1);
        }

        return 0;
    }
    u64 da[4] = {h, msg, wp, lp};
    return def_window_proc(da, wide);
}

static u64 ctrl_scrollbar_proc(Win *w, u32 msg, u64 wp, u64 lp, int wide)
{
    u64 h = hwnd_of(w);
    int vert = (w->style & SBS_VERT) != 0;
    ScrollState *sb = &w->sb[vert ? 1 : 0];

    if (msg == WM_PAINT) {
        Rect rc;
        int ne;

        u64 hdc = paint_begin(w, &rc, &ne);
        if (hdc) {
            Target t;

            if (draw_dc(hdc, &t)) {
                Rect cr = win_client(w), r = rect_move(cr, t.ox, t.oy);
                gfx_fill(&t.s, &t.clip, r, 0xDCE0E8);
                gfx_frame(&t.s, &t.clip, r, 0x9CA0B0);
                i32 span = sb->max - sb->min;
                i32 track = vert ? (r.y1 - r.y0) : (r.x1 - r.x0);
                i32 th = track > 24 ? 24 : track / 2;
                i32 off = (span > 0 && track > th)
                              ? (i32)((i64)(sb->pos - sb->min) * (track - th) / span)
                              : 0;
                Rect thumb = vert ? rect(r.x0 + 2, r.y0 + off, r.x1 - 2, r.y0 + off + th)
                                  : rect(r.x0 + off, r.y0 + 2, r.x0 + off + th, r.y1 - 2);
                gfx_fill(&t.s, &t.clip, thumb, C_OVERLAY1);
                damage(&t, r);
            }

            dc_release(hdc, 0);
        }

        return 0;
    }

    if (msg == WM_LBUTTONDOWN || (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON))) {
        Rect cr = win_client(w);
        i32 coord = vert ? (i32)(i16)(lp >> 16) : (i32)(i16)(lp & 0xFFFFu);

        i32 track = vert ? (cr.y1 - cr.y0) : (cr.x1 - cr.x0);
        if (track > 0 && sb->max > sb->min) {
            i32 npos = sb->min + (i32)((i64)coord * (sb->max - sb->min) / track);
            if (npos < sb->min) {
                npos = sb->min;
            }

            if (npos > sb->max) {
                npos = sb->max;
            }

            sb->pos = sb->track_pos = npos;
            invalidate(w, cr, 1);

            Win *par = w->parent ? win_mine(w->parent) : NULL;
            if (par) {
                u64 swp = (u32)(msg == WM_MOUSEMOVE ? SB_THUMBTRACK : SB_THUMBPOSITION) |
                          ((u64)(u16)npos << 16);
                win_call_proc(par, vert ? WM_VSCROLL : WM_HSCROLL, swp, h, 1);
            }
        }

        return 0;
    }

    if (msg == WM_ERASEBKGND) {
        return 1;
    }

    u64 da[4] = {h, msg, wp, lp};
    return def_window_proc(da, wide);
}

u64 def_dlg_proc_impl(Win *w, u32 msg, u64 wp, u64 lp, int wide)
{
    u64 h = hwnd_of(w);

    if (w->dlg_proc) {
        w->dlg_msgresult = 0;
        u64 r = call_user(w->dlg_proc, h, msg, wp, lp);

        if (msg == WM_INITDIALOG) {
            return r;
        }

        if (r) {
            return w->dlg_msgresult;
        }
    }

    if (msg == WM_CLOSE) {
        if (w->is_dlg) {
            w->dlg_ended = 1;
            w->dlg_result = IDCANCEL;
            sched_wake(w->owner->gui_state);
        } else {
            win_destroy(w);
        }

        return 0;
    }

    if (msg == WM_ERASEBKGND) {
        Target t;

        if (draw_dc(wp, &t)) {
            gfx_fill(&t.s, &t.clip, t.clip, g_syscolor[COLOR_BTNFACE]);
            damage(&t, t.clip);
            return 1;
        }
    }

    u64 da[4] = {h, msg, wp, lp};
    return def_window_proc(da, wide);
}

u64 ctrl_proc(Win *w, int kind, u32 msg, u64 wp, u64 lp, int wide)
{
    if (!w || !w->used) {
        return 0;
    }

    switch (kind) {
    case CTRL_STATIC: return ctrl_static_proc(w, msg, wp, lp, wide);
    case CTRL_BUTTON: return ctrl_button_proc(w, msg, wp, lp, wide);
    case CTRL_EDIT: return ctrl_edit_proc(w, msg, wp, lp, wide);
    case CTRL_LISTBOX: return ctrl_listbox_proc(w, msg, wp, lp, wide);
    case CTRL_SCROLLBAR: return ctrl_scrollbar_proc(w, msg, wp, lp, wide);
    case CTRL_DIALOG: return def_dlg_proc_impl(w, msg, wp, lp, wide);
    }
    u64 da[4] = {hwnd_of(w), msg, wp, lp};
    return def_window_proc(da, wide);
}

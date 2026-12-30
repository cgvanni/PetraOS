/* ui_kit.h -- PetraOS native GUI toolkit (standard fonts, controls, and UiEdit).
 *
 * CRT-free, header-only C/C++ toolkit built on ui.h and Win32 GDI so every
 * PetraOS-native app shares one consistent Catppuccin Mocha look and identical
 * text-editing behavior (word navigation, range selection, mouse drag/dblclick,
 * and OS clipboard copy/cut/paste).
 */
#pragma once
#include "ui.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------- standard fonts */

static __inline HFONT ui_font_create(const char *face, int px, int bold, int pitch_family)
{
    return CreateFontA(-px, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, 0, 0, 0, ANSI_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                       (DWORD)pitch_family, face);
}

static __inline HFONT ui_font_ui(int px, int bold)
{
    return ui_font_create("Segoe UI", px, bold, DEFAULT_PITCH | FF_SWISS);
}

static __inline HFONT ui_font_mono(int px, int bold)
{
    return ui_font_create("Consolas", px, bold, FIXED_PITCH | FF_MODERN);
}

/* -------------------------------------------------------- standard chrome */

enum { UI_BTN_DEFAULT = 0, UI_BTN_PRIMARY = 1, UI_BTN_DANGER = 2, UI_BTN_GHOST = 3 };

static __inline void ui_draw_btn(HDC dc, const RECT *r, const char *label, int font_h, int style,
                                 int hovered, int enabled, int active)
{
    COLORREF bg = C_SURFACE0, bd = C_SURFACE1, fg = C_TEXT;

    if (!enabled) {
        bg = (style == UI_BTN_GHOST) ? C_MANTLE : C_SURFACE0;
        bd = C_SURFACE0;
        fg = C_OVERLAY0;
    } else if (active || style == UI_BTN_PRIMARY) {
        bg = hovered ? C_LAVENDER : C_BLUE;
        bd = bg;
        fg = C_CRUST;
    } else if (style == UI_BTN_DANGER) {
        bg = hovered ? C_RED : C_SURFACE0;
        bd = C_RED;
        fg = hovered ? C_CRUST : C_RED;
    } else if (style == UI_BTN_GHOST) {
        bg = hovered ? C_SURFACE0 : C_MANTLE;
        bd = hovered ? C_SURFACE1 : C_MANTLE;
        fg = hovered ? C_TEXT : C_SUBTEXT;
    } else {
        bg = hovered ? C_SURFACE1 : C_SURFACE0;
        bd = hovered ? C_SURFACE2 : C_SURFACE1;
        fg = C_TEXT;
    }

    if (style == UI_BTN_GHOST && !hovered && !active) {
        /* Ghost button at rest: draw label only on parent surface */
    } else if (bg == bd) {
        round_fill(dc, r->left, r->top, r->right, r->bottom, 6, bg);
    } else {
        round_r(dc, r->left, r->top, r->right, r->bottom, 6, bg, bd);
    }

    if (label && label[0]) {
        ui_draw_center(dc, r, font_h, label, fg);
    }
}

static __inline void ui_draw_card(HDC dc, const RECT *r, int rad, COLORREF fill, COLORREF border)
{
    round_r(dc, r->left, r->top, r->right, r->bottom, rad, fill, border);
}

/* Pill badge (e.g. CMD, EXE, Batch, exFAT RW). Returns drawn width in pixels. */
static __inline int ui_draw_badge(HDC dc, int x, int y, int h, const char *text, int font_h,
                                  COLORREF bg, COLORREF fg)
{
    int tw = ui_text_w(dc, text, 7);
    int w = tw + 12;
    RECT r;
    r.left = x;
    r.top = y;
    r.right = x + w;
    r.bottom = y + h;
    round_fill(dc, r.left, r.top, r.right, r.bottom, h / 2, bg);
    SetTextColor(dc, fg);
    TextOutA(dc, x + 6, y + (h - font_h) / 2, text, mlen(text));
    return w;
}

/* Standard 36x20 Catppuccin pill toggle switch. */
static __inline void ui_draw_toggle(HDC dc, int x, int y, int on, int hovered)
{
    COLORREF track = on ? (hovered ? C_TEAL : C_GREEN) : (hovered ? C_SURFACE2 : C_SURFACE1);
    int kx = on ? (x + 19) : (x + 3);
    round_fill(dc, x, y, x + 36, y + 20, 10, track);
    round_fill(dc, kx, y + 3, kx + 14, y + 17, 7, on ? C_CRUST : C_TEXT);
}

/* Standard slim vertical scrollbar. Returns 1 if drawn, and fills *out_thumb if non-NULL. */
static __inline int ui_draw_scrollbar(HDC dc, const RECT *track, int total, int vis, int scroll,
                                      int active, RECT *out_thumb)
{
    int th, kh, max_sc, ty;
    RECT th_r;

    if (out_thumb) {
        out_thumb->left = out_thumb->top = out_thumb->right = out_thumb->bottom = 0;
    }

    if (!track || total <= vis || vis <= 0) {
        return 0;
    }

    th = track->bottom - track->top;
    if (th <= 8) {
        return 0;
    }

    kh = (int)((I64)th * vis / total);
    if (kh < 24) {
        kh = 24;
    }

    if (kh > th) {
        kh = th;
    }

    max_sc = total - vis;

    if (scroll < 0) {
        scroll = 0;
    }

    if (scroll > max_sc) {
        scroll = max_sc;
    }

    ty = track->top + (max_sc > 0 ? (int)((I64)(th - kh) * scroll / max_sc) : 0);
    th_r.left = track->left + 2;

    th_r.right = track->right - 2;
    if (th_r.right <= th_r.left + 2) {
        th_r.left = track->left;
        th_r.right = track->right;
    }

    th_r.top = ty;
    th_r.bottom = ty + kh;
    round_fill(dc, th_r.left, th_r.top, th_r.right, th_r.bottom, 3, active ? C_BLUE : C_SURFACE2);

    if (out_thumb) {
        *out_thumb = th_r;
    }

    return 1;
}

/* ----------------------------------------------------- word boundary utils */

static __inline int ui_is_word_ch(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static __inline int ui_word_left(const char *s, int pos)
{
    if (pos <= 0) {
        return 0;
    }

    pos--;
    while (pos > 0 && s[pos] == ' ') {
        pos--;
    }

    if (ui_is_word_ch(s[pos])) {
        while (pos > 0 && ui_is_word_ch(s[pos - 1])) {
            pos--;
        }
    } else {
        while (pos > 0 && !ui_is_word_ch(s[pos - 1]) && s[pos - 1] != ' ') {
            pos--;
        }
    }

    return pos;
}

static __inline int ui_word_right(const char *s, int len, int pos)
{
    if (pos >= len) {
        return len;
    }

    if (ui_is_word_ch(s[pos])) {
        while (pos < len && ui_is_word_ch(s[pos])) {
            pos++;
        }
    } else if (s[pos] != ' ') {
        while (pos < len && !ui_is_word_ch(s[pos]) && s[pos] != ' ') {
            pos++;
        }
    }

    while (pos < len && s[pos] == ' ') {
        pos++;
    }
    return pos;
}

static __inline void ui_word_bounds(const char *s, int len, int pos, int *out_lo, int *out_hi)
{
    int a, b;

    if (len <= 0) {
        *out_lo = *out_hi = 0;
        return;
    }

    if (pos >= len) {
        pos = len - 1;
    }

    if (pos < 0) {
        pos = 0;
    }

    a = b = pos;

    if (ui_is_word_ch(s[pos])) {
        while (a > 0 && ui_is_word_ch(s[a - 1])) {
            a--;
        }
        while (b < len && ui_is_word_ch(s[b])) {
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
        while (a > 0 && !ui_is_word_ch(s[a - 1]) && s[a - 1] != ' ') {
            a--;
        }
        while (b < len && !ui_is_word_ch(s[b]) && s[b] != ' ') {
            b++;
        }
    }

    *out_lo = a;
    *out_hi = b;
}

/* -------------------------------------------------- UiEdit (text box) */

typedef struct UiEdit {
    char *buf;
    int cap;
    int len;
    int cur;
    int anchor;   /* selection range is [min(cur,anchor)..max(cur,anchor)) */
    int scroll_x; /* horizontal pixel scroll */
    int dragging;
    int click_count; /* 1=caret, 2=word, 3=all */
    DWORD last_click_ms;
    int last_click_pos;
    RECT r;             /* last drawn bounding rectangle */
    int digits_only;    /* 1 = accept ASCII digits only */
    const char *forbid; /* optional NUL-terminated set of forbidden ASCII chars */
    COLORREF bg;        /* 0 = default C_MANTLE */
} UiEdit;

static __inline void ui_edit_init(UiEdit *e, char *buf, int cap, const char *initial)
{
    memset(e, 0, sizeof *e);
    e->buf = buf;
    e->cap = cap;

    if (buf && cap > 0) {
        scpy(buf, initial ? initial : "", cap);
        e->len = mlen(buf);
    }

    e->cur = e->anchor = e->len;
}

static __inline void ui_edit_set(UiEdit *e, const char *text, int select_all)
{
    if (!e || !e->buf || e->cap <= 0) {
        return;
    }

    scpy(e->buf, text ? text : "", e->cap);
    e->len = mlen(e->buf);
    e->cur = e->len;
    e->anchor = select_all ? 0 : e->len;
    e->scroll_x = 0;
    e->dragging = 0;
}

static __inline int ui_edit_has_sel(const UiEdit *e) { return e && e->cur != e->anchor; }

static __inline void ui_edit_sel_range(const UiEdit *e, int *lo, int *hi)
{
    if (e->cur <= e->anchor) {
        *lo = e->cur;
        *hi = e->anchor;
    } else {
        *lo = e->anchor;
        *hi = e->cur;
    }
}

static __inline void ui_edit_select_all(UiEdit *e)
{
    if (!e) {
        return;
    }

    e->anchor = 0;
    e->cur = e->len;
}

static __inline int ui_edit_delete_sel(UiEdit *e)
{
    int a, b;

    if (!e || e->cur == e->anchor) {
        return 0;
    }

    ui_edit_sel_range(e, &a, &b);
    memmove(e->buf + a, e->buf + b, (size_t)(e->len - b + 1));
    e->len -= (b - a);
    e->cur = e->anchor = a;
    return 1;
}

static __inline int ui_edit_insert_text(UiEdit *e, const char *s, int n)
{
    int i, changed = 0;

    if (!e || !e->buf || !s || n <= 0) {
        return 0;
    }

    if (e->cur != e->anchor) {
        ui_edit_delete_sel(e);
        changed = 1;
    }

    for (i = 0; i < n && e->len + 1 < e->cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r' || c == '\n') {
            break;
        }

        if (c < 32u || c >= 127u) {
            continue;
        }

        if (e->digits_only && (c < '0' || c > '9')) {
            continue;
        }

        if (e->forbid) {
            const char *f;
            int bad = 0;
            for (f = e->forbid; *f; f++) {
                if (*f == (char)c) {
                    bad = 1;
                    break;
                }
            }

            if (bad) {
                continue;
            }
        }

        memmove(e->buf + e->cur + 1, e->buf + e->cur, (size_t)(e->len - e->cur + 1));
        e->buf[e->cur++] = (char)c;
        e->len++;
        changed = 1;
    }
    e->anchor = e->cur;
    return changed;
}

static __inline int ui_edit_copy(const UiEdit *e, HWND hw)
{
    int a, b;

    if (!e || e->len <= 0) {
        return 0;
    }

    if (e->cur != e->anchor) {
        ui_edit_sel_range(e, &a, &b);
        return ui_clip_set(hw, e->buf + a, b - a);
    }

    return 0;
}

static __inline int ui_edit_cut(UiEdit *e, HWND hw)
{
    if (!e || e->cur == e->anchor) {
        return 0;
    }

    ui_edit_copy(e, hw);
    return ui_edit_delete_sel(e);
}

static __inline int ui_edit_paste(UiEdit *e, HWND hw)
{
    char tmp[512];
    int n;

    if (!e) {
        return 0;
    }

    n = ui_clip_get(hw, tmp, (int)sizeof tmp);
    if (n <= 0) {
        return 0;
    }

    return ui_edit_insert_text(e, tmp, n);
}

static __inline int ui_edit_char(UiEdit *e, WPARAM wp)
{
    char c = (char)wp;

    if (!e || (GetKeyState(VK_CONTROL) & 0x8000)) {
        return 0;
    }

    if ((unsigned char)c < 32u || (unsigned char)c >= 127u) {
        return 0;
    }

    return ui_edit_insert_text(e, &c, 1);
}

/* Handles navigation, selection, word deletion, and clipboard shortcuts.
 * Returns 1 if the key was consumed by the text box; sets *changed = 1 if buf changed. */
static __inline int ui_edit_keydown(UiEdit *e, HWND hw, WPARAM wp, int *changed)
{
    int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    int a, b, target;

    if (changed) {
        *changed = 0;
    }

    if (!e || !e->buf) {
        return 0;
    }

    if (ctrl) {
        if (wp == 'A') {
            ui_edit_select_all(e);
            return 1;
        }

        if (wp == 'C' || wp == VK_INSERT) {
            ui_edit_copy(e, hw);
            return 1;
        }

        if (wp == 'X') {
            if (ui_edit_cut(e, hw) && changed) {
                *changed = 1;
            }

            return 1;
        }

        if (wp == 'V') {
            if (ui_edit_paste(e, hw) && changed) {
                *changed = 1;
            }

            return 1;
        }
    }

    if (shift && wp == VK_INSERT) {
        if (ui_edit_paste(e, hw) && changed) {
            *changed = 1;
        }

        return 1;
    }

    if (shift && wp == VK_DELETE) {
        if (ui_edit_cut(e, hw) && changed) {
            *changed = 1;
        }

        return 1;
    }

    switch (wp) {
    case VK_LEFT:
        if (!shift && !ctrl && e->cur != e->anchor) {
            ui_edit_sel_range(e, &a, &b);
            e->cur = e->anchor = a;
        } else {
            target = ctrl ? ui_word_left(e->buf, e->cur) : (e->cur > 0 ? e->cur - 1 : 0);
            e->cur = target;

            if (!shift) {
                e->anchor = e->cur;
            }
        }

        return 1;

    case VK_RIGHT:
        if (!shift && !ctrl && e->cur != e->anchor) {
            ui_edit_sel_range(e, &a, &b);
            e->cur = e->anchor = b;
        } else {
            target = ctrl ? ui_word_right(e->buf, e->len, e->cur)
                          : (e->cur < e->len ? e->cur + 1 : e->len);
            e->cur = target;

            if (!shift) {
                e->anchor = e->cur;
            }
        }

        return 1;

    case VK_HOME:
        e->cur = 0;

        if (!shift) {
            e->anchor = e->cur;
        }

        return 1;

    case VK_END:
        e->cur = e->len;

        if (!shift) {
            e->anchor = e->cur;
        }

        return 1;

    case VK_BACK:
        if (e->cur != e->anchor) {
            ui_edit_delete_sel(e);

            if (changed) {
                *changed = 1;
            }
        } else if (e->cur > 0) {
            target = ctrl ? ui_word_left(e->buf, e->cur) : (e->cur - 1);
            memmove(e->buf + target, e->buf + e->cur, (size_t)(e->len - e->cur + 1));
            e->len -= (e->cur - target);
            e->cur = e->anchor = target;

            if (changed) {
                *changed = 1;
            }
        }

        return 1;

    case VK_DELETE:
        if (e->cur != e->anchor) {
            ui_edit_delete_sel(e);

            if (changed) {
                *changed = 1;
            }
        } else if (e->cur < e->len) {
            target = ctrl ? ui_word_right(e->buf, e->len, e->cur) : (e->cur + 1);
            memmove(e->buf + e->cur, e->buf + target, (size_t)(e->len - target + 1));
            e->len -= (target - e->cur);
            e->anchor = e->cur;

            if (changed) {
                *changed = 1;
            }
        }

        return 1;
    }
    return 0;
}

static __inline int ui_edit_pos_from_x(HDC dc, HFONT font, const UiEdit *e, int mx)
{
    HGDIOBJ old = NULL;
    int tx0, target, pos = 0, i;

    if (!e || e->len <= 0) {
        return 0;
    }

    if (dc && font) {
        old = SelectObject(dc, font);
    }

    tx0 = e->r.left + 8;

    target = mx - tx0 + e->scroll_x;
    if (target > 0) {
        int prev_w = 0;
        for (i = 1; i <= e->len; i++) {
            int w = dc ? ui_text_wn(dc, e->buf, i, 7) : i * 7;
            if (w >= target) {
                pos = (target - prev_w < w - target) ? (i - 1) : i;
                break;
            }

            prev_w = w;
            pos = i;
        }
    }

    if (dc && old) {
        SelectObject(dc, old);
    }

    return pos;
}

static __inline int ui_edit_mousedown(UiEdit *e, HWND hw, HFONT font, int mx, int my, int shift)
{
    HDC dc;
    int pos;
    DWORD now;

    if (!e || !pt_in(&e->r, mx, my)) {
        return 0;
    }

    dc = GetDC(hw);
    pos = ui_edit_pos_from_x(dc, font, e, mx);

    if (dc) {
        ReleaseDC(hw, dc);
    }

    now = GetTickCount();
    if (!shift && now - e->last_click_ms < 450 && pos >= e->last_click_pos - 1 &&
        pos <= e->last_click_pos + 1) {
        e->click_count++;

        if (e->click_count > 3) {
            e->click_count = 1;
        }
    } else {
        e->click_count = 1;
    }

    e->last_click_ms = now;
    e->last_click_pos = pos;

    if (e->click_count == 2) {
        int a, b;
        ui_word_bounds(e->buf, e->len, pos, &a, &b);
        e->anchor = a;
        e->cur = b;
        e->dragging = 0;
    } else if (e->click_count == 3) {
        ui_edit_select_all(e);
        e->dragging = 0;
    } else {
        e->cur = pos;

        if (!shift) {
            e->anchor = pos;
        }

        e->dragging = 1;
        SetCapture(hw);
    }

    return 1;
}

static __inline int ui_edit_mousemove(UiEdit *e, HWND hw, HFONT font, int mx)
{
    HDC dc;
    int pos;

    if (!e || !e->dragging) {
        return 0;
    }

    dc = GetDC(hw);
    pos = ui_edit_pos_from_x(dc, font, e, mx);

    if (dc) {
        ReleaseDC(hw, dc);
    }

    if (pos != e->cur) {
        e->cur = pos;
        return 1;
    }

    return 0;
}

static __inline int ui_edit_mouseup(UiEdit *e)
{
    if (!e || !e->dragging) {
        return 0;
    }

    e->dragging = 0;
    ReleaseCapture();
    return 1;
}

static __inline void ui_edit_draw(HDC dc, HFONT font, int font_h, UiEdit *e, const RECT *r,
                                  int focused, const char *placeholder, COLORREF border_override)
{
    HGDIOBJ old;
    COLORREF bg, bd;
    int inner_x, inner_r, inner_w, ty, cur_px, total_px;
    RECT clip;

    if (!e || !r || r->right <= r->left + 8) {
        return;
    }

    e->r = *r;
    bg = e->bg ? e->bg : C_MANTLE;
    bd = border_override ? border_override : (focused ? C_BLUE : C_SURFACE1);
    round_r(dc, r->left, r->top, r->right, r->bottom, 6, bg, bd);

    old = font ? SelectObject(dc, font) : NULL;
    inner_x = r->left + 8;
    inner_r = r->right - 8;
    inner_w = inner_r - inner_x;
    ty = r->top + ((r->bottom - r->top) - font_h) / 2;

    if (inner_w > 4) {
        int st = 0, en, st_px;
        cur_px = ui_text_wn(dc, e->buf, e->cur, 7);
        total_px = ui_text_wn(dc, e->buf, e->len, 7);

        if (cur_px - e->scroll_x > inner_w - 4) {
            e->scroll_x = cur_px - inner_w + 4;
        }

        if (cur_px - e->scroll_x < 0) {
            e->scroll_x = cur_px;
        }

        if (total_px <= inner_w) {
            e->scroll_x = 0;
        } else if (e->scroll_x > total_px - inner_w + 6) {
            e->scroll_x = total_px - inner_w + 6;
        }

        if (e->scroll_x < 0) {
            e->scroll_x = 0;
        }

        /* Snap scroll_x to first character >= scroll_x so TextOutA never overflows inner box */
        while (st < e->len && ui_text_wn(dc, e->buf, st, 7) < e->scroll_x) {
            st++;
        }

        if (st > e->cur) {
            st = e->cur;
        }

        st_px = ui_text_wn(dc, e->buf, st, 7);
        e->scroll_x = st_px;

        en = st;
        while (en < e->len && ui_text_wn(dc, e->buf + st, en - st + 1, 7) <= inner_w) {
            en++;
        }

        clip.left = inner_x;
        clip.top = r->top + 2;
        clip.right = inner_r;
        clip.bottom = r->bottom - 2;

        if (e->len == 0) {
            if (placeholder && placeholder[0]) {
                ui_draw_ellipsis(dc, inner_x, ty, inner_w, placeholder, C_OVERLAY0);
            }
        } else {
            if (focused && e->cur != e->anchor) {
                int a, b, x0, x1;
                ui_edit_sel_range(e, &a, &b);
                x0 = inner_x + ui_text_wn(dc, e->buf, a, 7) - st_px;
                x1 = inner_x + ui_text_wn(dc, e->buf, b, 7) - st_px;

                if (x0 < clip.left) {
                    x0 = clip.left;
                }

                if (x1 > clip.right) {
                    x1 = clip.right;
                }

                if (x1 > x0) {
                    fill_r(dc, x0, r->top + 4, x1, r->bottom - 4, C_SURFACE1);
                }
            }

            if (en > st) {
                SetTextColor(dc, C_TEXT);
                TextOutA(dc, inner_x, ty, e->buf + st, en - st);
            }
        }

        if (focused) {
            int cx = inner_x + cur_px - st_px;
            if (cx >= inner_x && cx <= inner_r) {
                fill_r(dc, cx, r->top + 5, cx + 2, r->bottom - 5, C_BLUE);
            }
        }
    }

    if (old) {
        SelectObject(dc, old);
    }
}

#ifdef __cplusplus
}
#endif

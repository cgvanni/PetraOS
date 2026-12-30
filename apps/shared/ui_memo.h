/* ui_memo.h -- A text box of several lines, with word wrap, selection and the clipboard.
 * Include it after ui_kit.h. No C runtime. The owner draws it with ui_memo_draw(), which also
 * keeps the DC and font that the keyboard and mouse functions measure with.
 */
#pragma once

#define UI_MEMO_LINES 700

typedef struct UiMemo {
    char *buf;
    int cap, len, cur, anchor;
    int top; /* first visible line */
    int nlines, vis;
    int start[UI_MEMO_LINES + 1];
    int wrap_w, dirty, follow; /* follow: scroll to the caret at the next drawing */
    int dragging;
    RECT r;
    HDC dc;
    HFONT font;
    int lh;
    RECT sb;
    int sb_drag, sb_y, sb_top;
    int click_count, last_click_pos;
    DWORD last_click_ms;
} UiMemo;

static void ui_memo_set(UiMemo *m, char *buf, int cap, const char *text)
{
    m->buf = buf;
    m->cap = cap;

    if (text != buf) {
        scpy(buf, text, cap);
    }

    m->len = m->cur = m->anchor = mlen(buf);
    m->top = m->dragging = m->sb_drag = m->click_count = 0;
    m->last_click_ms = 0;
    m->sb.left = m->sb.top = m->sb.right = m->sb.bottom = 0;
    m->dirty = m->follow = 1;
}

static int ui_memo_is_utf8_cont(unsigned char c) { return (c & 0xC0) == 0x80; }

static void ui_memo_sel_range(const UiMemo *m, int *lo, int *hi)
{
    if (m->cur < m->anchor) {
        *lo = m->cur;
        *hi = m->anchor;
    } else {
        *lo = m->anchor;
        *hi = m->cur;
    }
}

static void ui_memo_clamp_top(UiMemo *m)
{
    if (m->top > m->nlines - m->vis) {
        m->top = m->nlines - m->vis;
    }

    if (m->top < 0) {
        m->top = 0;
    }
}

static int ui_memo_w(const UiMemo *m, int a, int b)
{
    return b > a ? ui_text_wn(m->dc, m->buf + a, b - a, 8) : 0;
}

/* Where the line that starts at a ends: at a line break, or before the word that does not fit. */
static int ui_memo_line_end(const UiMemo *m, int a, int *next)
{
    int e = a, lo, hi;
    while (e < m->len && m->buf[e] != '\n') {
        e++;
    }

    if (ui_memo_w(m, a, e) <= m->wrap_w) {
        *next = e < m->len ? e + 1 : e;
        return e;
    }

    lo = a + 1;
    hi = e;
    while (lo < hi) { /* the longest beginning that fits */
        int mid = (lo + hi + 1) / 2;
        if (ui_memo_w(m, a, mid) <= m->wrap_w) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    while (lo > a + 1 && ui_memo_is_utf8_cont((unsigned char)m->buf[lo])) {
        lo--;
    }
    for (e = lo; e > a && m->buf[e - 1] != ' '; e--) {
    }

    if (e == a) {
        e = lo; /* one long word */
    }

    *next = e;
    return e;
}

static void ui_memo_layout(UiMemo *m, int w)
{
    int a = 0, next = 0, e;

    if (!m->dirty && m->wrap_w == w) {
        return;
    }

    m->wrap_w = w;
    m->dirty = 0;
    m->nlines = 0;
    for (;;) {
        int trailing_newline;
        m->start[m->nlines++] = a;
        e = ui_memo_line_end(m, a, &next);

        if (m->nlines == UI_MEMO_LINES) {
            break;
        }

        /* When the text ends with '\n' (e < len, next == len), emit a trailing empty line for the
         * caret. */
        trailing_newline = (e < m->len && next == m->len);
        if (next >= m->len && !trailing_newline) {
            break;
        }

        a = next;
    }
    /* Sentinel past m->len so ui_memo_line_of never walks past the last line. */
    m->start[m->nlines] = m->len + 1;
}

static int ui_memo_line_of(const UiMemo *m, int pos)
{
    int i = m->nlines - 1;
    while (i > 0 && m->start[i] > pos) {
        i--;
    }
    return i;
}

/* The end of the text of line i, without its line break. */
static int ui_memo_end_of(const UiMemo *m, int i)
{
    int e = i + 1 < m->nlines ? m->start[i + 1] : m->len;
    if (i + 1 < m->nlines && e > m->start[i] && m->buf[e - 1] == '\n') {
        e--;
    }

    return e;
}

/* On a soft-wrapped line, step back one UTF-8 character from the wrap boundary
 * so the caret stays visually on line i instead of jumping onto line i + 1. */
static int ui_memo_stay_on_wrapped_line(const UiMemo *m, int line, int pos)
{
    int start = m->start[line];
    int end = ui_memo_end_of(m, line);

    int is_soft_wrap = (line + 1 < m->nlines && end == m->start[line + 1] && end > start &&
                        m->buf[end - 1] != '\n');
    if (is_soft_wrap && pos >= end) {
        pos = end - 1;
        while (pos > start && ui_memo_is_utf8_cont((unsigned char)m->buf[pos])) {
            pos--;
        }
    }

    return pos;
}

static int ui_memo_pos_in_line(const UiMemo *m, int i, int x)
{
    int a = m->start[i], e = ui_memo_end_of(m, i), p = a, w = 0;
    while (p < e) {
        int q = p + 1, nw;
        while (q < e && ui_memo_is_utf8_cont((unsigned char)m->buf[q])) {
            q++;
        }

        nw = ui_memo_w(m, a, q);
        if (x < (w + nw) / 2) {
            break;
        }

        w = nw;
        p = q;
    }
    return ui_memo_stay_on_wrapped_line(m, i, p);
}

static void ui_memo_draw(HDC dc, HFONT font, int font_h, UiMemo *m, const RECT *r, int focused,
                         const char *hint)
{
    int i, a, b, line, y;
    HGDIOBJ old = SelectObject(dc, font);
    ui_memo_sel_range(m, &a, &b);
    m->dc = dc;
    m->font = font;
    m->r = *r;
    m->lh = font_h + 4;
    ui_memo_layout(m, r->right - r->left - 26);

    m->vis = (r->bottom - r->top - 12) / m->lh;
    if (m->vis < 1) {
        m->vis = 1;
    }

    line = ui_memo_line_of(m, m->cur);

    if (m->follow) {
        if (line < m->top) {
            m->top = line;
        }

        if (line >= m->top + m->vis) {
            m->top = line - m->vis + 1;
        }

        m->follow = 0;
    }

    ui_memo_clamp_top(m);
    for (i = m->top; i < m->nlines && i < m->top + m->vis; i++) {
        int s = m->start[i], e = ui_memo_end_of(m, i), x = r->left + 9;
        y = r->top + 6 + (i - m->top) * m->lh;

        if (focused && a < b && a <= e && b > s) {
            int x0 = x + ui_memo_w(m, s, a > s ? a : s);
            int x1 = x + ui_memo_w(m, s, b < e ? b : e);

            if (b > e) {
                x1 += 5;
            }

            fill_r(dc, x0, y, x1, y + m->lh, C_SURFACE2);
        }

        SetTextColor(dc, C_TEXT);

        if (e > s) {
            TextOutA(dc, x, y + 2, m->buf + s, e - s);
        }

        if (focused && i == line) {
            int cx = x + ui_memo_w(m, s, m->cur);
            fill_r(dc, cx, y + 1, cx + 2, y + m->lh - 1, C_MAUVE);
        }
    }

    if (!m->len && hint) {
        SetTextColor(dc, C_OVERLAY0);
        TextOutA(dc, r->left + 12, r->top + 8, hint, mlen(hint));
    }

    m->sb.left = m->sb.top = m->sb.right = m->sb.bottom = 0;

    if (m->nlines > m->vis) {
        RECT tr;
        tr.left = r->right - 12;
        tr.right = r->right - 3;
        tr.top = r->top + 4;
        tr.bottom = r->bottom - 4;
        ui_draw_scrollbar(dc, &tr, m->nlines, m->vis, m->top, m->sb_drag, &m->sb);
    }

    SelectObject(dc, old);
}

static int ui_memo_delete_sel(UiMemo *m)
{
    int a, b;
    ui_memo_sel_range(m, &a, &b);

    if (a == b) {
        return 0;
    }

    memmove(m->buf + a, m->buf + b, (size_t)(m->len - b + 1));
    m->len -= b - a;
    m->cur = m->anchor = a;
    m->dirty = m->follow = 1;
    return 1;
}

static void ui_memo_insert(UiMemo *m, const char *s, int n)
{
    int i;
    ui_memo_delete_sel(m);
    for (i = 0; i < n && m->len + 1 < m->cap; i++) {
        char c = s[i] == '\t' ? ' ' : s[i];
        if ((unsigned char)c < 32 && c != '\n') {
            continue;
        }

        memmove(m->buf + m->cur + 1, m->buf + m->cur, (size_t)(m->len - m->cur + 1));
        m->buf[m->cur++] = c;
        m->len++;
    }
    m->anchor = m->cur;
    m->dirty = m->follow = 1;
}

static int ui_memo_step(const UiMemo *m, int p, int d)
{
    do {
        p += d;
    } while (p > 0 && p < m->len && ui_memo_is_utf8_cont((unsigned char)m->buf[p]));

    if (p < 0) {
        return 0;
    }

    if (p > m->len) {
        return m->len;
    }

    return p;
}

static int ui_memo_is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
static int ui_memo_is_word(char c) { return ui_is_word_ch(c) || (unsigned char)c >= 0x80; }

static int ui_memo_word_left(const UiMemo *m, int p)
{
    if (p <= 0) {
        return 0;
    }

    while (p > 0 && ui_memo_is_ws(m->buf[p - 1])) {
        p--;
    }

    if (p > 0 && ui_memo_is_word(m->buf[p - 1])) {
        while (p > 0 && ui_memo_is_word(m->buf[p - 1])) {
            p--;
        }
    } else if (p > 0) {
        while (p > 0 && !ui_memo_is_word(m->buf[p - 1]) && !ui_memo_is_ws(m->buf[p - 1])) {
            p--;
        }
    }

    return p;
}

static int ui_memo_word_right(const UiMemo *m, int p)
{
    if (p >= m->len) {
        return m->len;
    }

    if (ui_memo_is_ws(m->buf[p])) {
        while (p < m->len && ui_memo_is_ws(m->buf[p])) {
            p++;
        }
    } else if (ui_memo_is_word(m->buf[p])) {
        while (p < m->len && ui_memo_is_word(m->buf[p])) {
            p++;
        }
        while (p < m->len && (m->buf[p] == ' ' || m->buf[p] == '\t')) {
            p++;
        }
    } else {
        while (p < m->len && !ui_memo_is_word(m->buf[p]) && !ui_memo_is_ws(m->buf[p])) {
            p++;
        }
        while (p < m->len && (m->buf[p] == ' ' || m->buf[p] == '\t')) {
            p++;
        }
    }

    return p;
}

static void ui_memo_select_word(UiMemo *m, int pos)
{
    int a, b;

    if (m->len <= 0) {
        m->anchor = m->cur = 0;
        return;
    }

    if (pos >= m->len) {
        pos = m->len - 1;
    }

    if (pos < 0) {
        pos = 0;
    }

    a = b = pos;

    if (m->buf[pos] == '\n') {
        m->anchor = m->cur = pos;
        return;
    }

    if (ui_memo_is_word(m->buf[pos])) {
        while (a > 0 && ui_memo_is_word(m->buf[a - 1])) {
            a--;
        }
        while (b < m->len && ui_memo_is_word(m->buf[b])) {
            b++;
        }
    } else if (m->buf[pos] == ' ' || m->buf[pos] == '\t') {
        while (a > 0 && (m->buf[a - 1] == ' ' || m->buf[a - 1] == '\t')) {
            a--;
        }
        while (b < m->len && (m->buf[b] == ' ' || m->buf[b] == '\t')) {
            b++;
        }
    } else {
        while (a > 0 && !ui_memo_is_word(m->buf[a - 1]) && !ui_memo_is_ws(m->buf[a - 1])) {
            a--;
        }
        while (b < m->len && !ui_memo_is_word(m->buf[b]) && !ui_memo_is_ws(m->buf[b])) {
            b++;
        }
    }

    m->anchor = a;
    m->cur = b;
}

/* Returns 1 if the key was for the text box. Enter is up to the owner. */
static int ui_memo_key(UiMemo *m, HWND hw, WPARAM vk)
{
    int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    int to = m->cur;
    int line, x;

    if (ctrl && vk == 'A') {
        m->anchor = 0;
        m->cur = m->len;
        return 1;
    }

    if (ctrl && (vk == 'C' || vk == 'X')) {
        int a, b;
        ui_memo_sel_range(m, &a, &b);

        if (a == b) {
            return 0;
        }

        ui_clip_set(hw, m->buf + a, b - a);

        if (vk == 'X') {
            ui_memo_delete_sel(m);
        }

        return 1;
    }

    if (ctrl && vk == 'V') {
        char *t = (char *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)m->cap);
        if (t) {
            int n = ui_clip_get(hw, t, m->cap);
            if (n > 0) {
                ui_memo_insert(m, t, n);
            }

            HeapFree(GetProcessHeap(), 0, t);
        }

        return 1;
    }

    if (vk == VK_BACK || vk == VK_DELETE) {
        if (m->cur == m->anchor) {
            if (ctrl) {
                m->anchor =
                    (vk == VK_BACK) ? ui_memo_word_left(m, m->cur) : ui_memo_word_right(m, m->cur);
            } else {
                m->anchor = ui_memo_step(m, m->cur, vk == VK_BACK ? -1 : 1);
            }
        }

        ui_memo_delete_sel(m);
        return 1;
    }

    if (!m->dc) {
        return 0;
    }

    SelectObject(m->dc, m->font);

    if (m->dirty) {
        ui_memo_layout(m, m->wrap_w);
    }

    line = ui_memo_line_of(m, m->cur);
    x = ui_memo_w(m, m->start[line], m->cur);
    switch (vk) {
    case VK_LEFT:
        if (!shift && !ctrl && m->cur != m->anchor) {
            int a, b;
            ui_memo_sel_range(m, &a, &b);
            to = a;
        } else {
            to = ctrl ? ui_memo_word_left(m, m->cur) : ui_memo_step(m, m->cur, -1);
        }

        break;
    case VK_RIGHT:
        if (!shift && !ctrl && m->cur != m->anchor) {
            int a, b;
            ui_memo_sel_range(m, &a, &b);
            to = b;
        } else {
            to = ctrl ? ui_memo_word_right(m, m->cur) : ui_memo_step(m, m->cur, 1);
        }

        break;
    case VK_UP:
        if (line <= 0) {
            return 0;
        }

        to = ui_memo_pos_in_line(m, line - 1, x);
        break;
    case VK_DOWN:
        if (line + 1 >= m->nlines) {
            return 0;
        }

        to = ui_memo_pos_in_line(m, line + 1, x);
        break;
    case VK_PRIOR: to = ui_memo_pos_in_line(m, line > m->vis ? line - m->vis : 0, x); break;
    case VK_NEXT:
        to = ui_memo_pos_in_line(m, line + m->vis < m->nlines ? line + m->vis : m->nlines - 1, x);
        break;
    case VK_HOME: to = ctrl ? 0 : m->start[line]; break;
    case VK_END:
        to = ctrl ? m->len : ui_memo_stay_on_wrapped_line(m, line, ui_memo_end_of(m, line));
        break;
    default: return 0;
    }
    m->cur = to;

    if (!shift) {
        m->anchor = to;
    }

    m->follow = 1;
    return 1;
}

static int ui_memo_char(UiMemo *m, WPARAM wp)
{
    char c = (char)wp;

    if (wp < 32 || wp == 127 || (GetKeyState(VK_CONTROL) & 0x8000)) {
        return 0;
    }

    ui_memo_insert(m, &c, 1);
    return 1;
}

static int ui_memo_pos_at(UiMemo *m, int x, int y)
{
    int i = m->top + (y - m->r.top - 6) / (m->lh ? m->lh : 1);

    if (y < m->r.top + 6) {
        i = m->top - 1;
    }

    if (i < 0) {
        i = 0;
    }

    if (i >= m->nlines) {
        i = m->nlines - 1;
    }

    SelectObject(m->dc, m->font);
    return ui_memo_pos_in_line(m, i, x - m->r.left - 9);
}

static int ui_memo_down(UiMemo *m, HWND hw, int x, int y)
{
    int pos, shift;
    DWORD now;

    if (!m->dc || !pt_in(&m->r, x, y)) {
        return 0;
    }

    if (m->nlines > m->vis && m->sb.bottom > m->sb.top && x >= m->r.right - 16) {
        if (y >= m->sb.top && y < m->sb.bottom) {
            m->sb_drag = 1;
            m->sb_y = y;
            m->sb_top = m->top;
            SetCapture(hw);
        } else {
            m->top += y < m->sb.top ? -m->vis : m->vis;
            ui_memo_clamp_top(m);
        }

        return 1;
    }

    pos = ui_memo_pos_at(m, x, y);
    shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

    now = GetTickCount();
    if (!shift && now - m->last_click_ms < 450 && pos >= m->last_click_pos - 1 &&
        pos <= m->last_click_pos + 1) {
        m->click_count++;

        if (m->click_count > 3) {
            m->click_count = 1;
        }
    } else {
        m->click_count = 1;
    }

    m->last_click_ms = now;
    m->last_click_pos = pos;

    if (m->click_count == 2) {
        ui_memo_select_word(m, pos);
        m->dragging = 0;
    } else if (m->click_count == 3) {
        int a = pos, b = pos;
        while (a > 0 && m->buf[a - 1] != '\n') {
            a--;
        }
        while (b < m->len && m->buf[b] != '\n') {
            b++;
        }
        m->anchor = a;
        m->cur = b;
        m->dragging = 0;
    } else {
        m->cur = pos;

        if (!shift) {
            m->anchor = m->cur;
        }

        m->dragging = 1;
        SetCapture(hw);
    }

    return 1;
}
static __inline int ui_memo_dblclick(UiMemo *m, int x, int y)
{
    if (!m->dc || !pt_in(&m->r, x, y)) {
        return 0;
    }

    ui_memo_select_word(m, ui_memo_pos_at(m, x, y));
    m->dragging = 0;
    return 1;
}
static int ui_memo_move(UiMemo *m, int x, int y)
{
    if (m->sb_drag) {
        int track = (m->r.bottom - m->r.top - 8) - (m->sb.bottom - m->sb.top);

        int max_top = m->nlines - m->vis;
        if (track > 0 && max_top > 0) {
            m->top = m->sb_top + (y - m->sb_y) * max_top / track;
        }

        if (m->top > max_top) {
            m->top = max_top;
        }

        if (m->top < 0) {
            m->top = 0;
        }

        return 1;
    }

    if (!m->dragging) {
        return 0;
    }

    m->cur = ui_memo_pos_at(m, x, y);
    m->follow = 1;
    return 1;
}
static int ui_memo_up(UiMemo *m)
{
    if (m->sb_drag) {
        m->sb_drag = 0;
        ReleaseCapture();
        return 1;
    }

    if (!m->dragging) {
        return 0;
    }

    m->dragging = 0;
    ReleaseCapture();
    return 1;
}
static void ui_memo_wheel(UiMemo *m, int lines)
{
    m->top -= lines;
    ui_memo_clamp_top(m);
}

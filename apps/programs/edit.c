/* edit.c - modern lightweight GUI text & code editor for PetraOS (and Windows).
 *
 * Features:
 *   - Native Win32 file dialogs (GetOpenFileNameA / GetSaveFileNameA)
 *   - Unified 48 px header bar matching files.exe: vector-icon pill buttons,
 *     modified-accent Save, file path pill with amber dot, clickable syntax badge
 *   - Dual typography: Segoe UI for chrome & status bar, Consolas for code & gutter
 *   - Syntax highlighting for C/C++, Python, Batch/Shell, JSON/Config, Markdown
 *   - Word-grouped Undo (Ctrl+Z) + Redo (Ctrl+Y / Ctrl+Shift+Z)
 *   - Live Find bar (Ctrl+F, match counter, Prev/Next, live row highlights) & Go To Line (Ctrl+G)
 *   - Matching bracket highlight, double-click word select, Ctrl+Left/Right, Shift+Tab unindent
 *   - Incremental backbuffer rendering with 10 px hover-highlighted scrollbar
 */
#include "ui_kit.h"
#include <commdlg.h>

#define C_BLUE_DIM   RGB(44, 58, 92)
#define C_GREEN_DIM  RGB(42, 74, 56)
#define C_TEAL_DIM   RGB(38, 68, 66)
#define C_MAUVE_DIM  RGB(64, 50, 86)
#define C_YELLOW_DIM RGB(76, 66, 44)
#define C_PEACH_DIM  RGB(78, 56, 44)
#define C_SELBG      RGB(62, 74, 112)
#define C_FINDBG     RGB(76, 66, 44)
#define C_FINDACT    RGB(115, 92, 48)
#define C_ROWCUR     RGB(39, 41, 58)

#define HEADER_H 48
#define BAR_H    36
#define STATUS_H 26
#define GUTTER_W 54
#define SCROLL_W 10
#define LINE_PAD 3
#define MAX_FILE (512 * 1024)
#define MAX_UNDO 32

enum {
    ID_NEW = 1,
    ID_OPEN,
    ID_SAVE,
    ID_SAVEAS,
    ID_UNDO,
    ID_REDO,
    ID_FIND,
    ID_GOTO,
    ID_CUT,
    ID_COPY,
    ID_PASTE,
    ID_SYNTAX,
    ID_FIND_PREV,
    ID_FIND_NEXT,
    ID_GOTO_GO,
    ID_BAR_CLOSE
};
enum { BAR_NONE = 0, BAR_FIND, BAR_GOTO };
enum { SYN_NONE = 0, SYN_C, SYN_PY, SYN_BAT, SYN_CFG, SYN_MD, SYN_COUNT };

typedef struct UndoEntry {
    char *data;
    int len, cur;
} UndoEntry;

static HWND g_hwnd;
static HFONT g_font_ui, g_font_ui_bold, g_font_mono;
static int g_cw = 900, g_ch = 580;
static int g_ui_w = 7, g_ui_h = 16;
static int g_char_w = 8, g_char_h = 17, g_line_h = 20;

/* Document buffer (LF-normalized in memory) */
static char *g_text;
static int g_len, g_cap, g_cur, g_sel_anchor = -1, g_want_col = -1;
static int g_scroll_y, g_scroll_x, g_modified, g_syntax;
static char g_path[300], g_status[128];

/* Cached line starts */
static int *g_lines;
static int g_nlines, g_lines_cap;

/* Undo & Redo stacks */
static UndoEntry g_undo[MAX_UNDO], g_redo[MAX_UNDO];
static int g_undo_cnt, g_redo_cnt, g_typing_end = -1;
static char g_typing_last;

/* Internal clipboard */
static char *g_clip;
static int g_clip_len;

/* Header & inline Find/GoTo bar state */
static UiBtn g_btns[16], g_bar_btns[4];
static int g_nbtns, g_hover_btn = -1, g_div1_x, g_div2_x;
static RECT g_path_pill, g_bar_input;
static int g_bar_mode, g_bar_focus;
static int g_find_origin, g_find_total, g_find_idx, g_nbar_btns, g_hover_bar = -1;
static char g_bar_buf[256], g_last_find[256];
static UiEdit g_bar_edit;

/* Mouse state */
static int g_dragging_sel, g_sb_drag, g_sb_drag_y, g_sb_drag_scroll, g_sb_hover;

static void refresh(void);
static void update_find_stats(void);

/* ----------------------------------------------------------- string/mem */

static int is_id1(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int is_id(char c) { return is_id1(c) || (c >= '0' && c <= '9'); }
static int is_dig(char c) { return c >= '0' && c <= '9'; }
static void *xalloc(size_t n) { return HeapAlloc(GetProcessHeap(), 0, n ? n : 1); }
static void xfree(void *p)
{
    if (p) {
        HeapFree(GetProcessHeap(), 0, p);
    }
}

static const char *base_name(const char *path)
{
    const char *p = path;
    for (const char *s = path; *s; s++) {
        if (*s == '\\' || *s == '/') {
            p = s + 1;
        }
    }
    return p;
}

static void dir_of_path(const char *path, char *out, int cap)
{
    int n = (int)(base_name(path) - path);
    if (n <= 0) {
        out[0] = 0;
        return;
    }

    if (n > 3 && (path[n - 1] == '\\' || path[n - 1] == '/')) {
        n--;
    }

    if (n >= cap) {
        n = cap - 1;
    }

    memcpy(out, path, (size_t)n);
    out[n] = 0;
}

static const char *ext_of_path(const char *path)
{
    const char *dot = NULL;
    for (const char *p = base_name(path); *p; p++) {
        if (*p == '.') {
            dot = p + 1;
        }
    }
    return dot;
}

static void detect_syntax(const char *path)
{
    const char *dot = ext_of_path(path);
    if (!dot || !*dot) {
        g_syntax = SYN_NONE;
        return;
    }

    if (!sicmp(dot, "c") || !sicmp(dot, "h") || !sicmp(dot, "cpp") || !sicmp(dot, "hpp") ||
        !sicmp(dot, "cc") || !sicmp(dot, "cxx")) {
        g_syntax = SYN_C;
    } else if (!sicmp(dot, "py")) {
        g_syntax = SYN_PY;
    } else if (!sicmp(dot, "cmd") || !sicmp(dot, "bat") || !sicmp(dot, "sh")) {
        g_syntax = SYN_BAT;
    } else if (!sicmp(dot, "json") || !sicmp(dot, "cfg") || !sicmp(dot, "ini") ||
               !sicmp(dot, "toml")) {
        g_syntax = SYN_CFG;
    } else if (!sicmp(dot, "md") || !sicmp(dot, "markdown")) {
        g_syntax = SYN_MD;
    } else {
        g_syntax = SYN_NONE;
    }
}

static const char *syntax_label(int syn)
{
    static const char *const nm[] = {"Plain", "C/C++", "Python", "Batch", "JSON/Cfg", "Markdown"};
    return (syn >= 0 && syn < SYN_COUNT) ? nm[syn] : "Plain";
}

static void syntax_colors(int syn, COLORREF *fg, COLORREF *bg)
{
    static const COLORREF fgs[] = {C_SUBTEXT, C_BLUE, C_GREEN, C_PEACH, C_TEAL, C_MAUVE};
    static const COLORREF bgs[] = {C_SURFACE0,  C_BLUE_DIM, C_GREEN_DIM,
                                   C_PEACH_DIM, C_TEAL_DIM, C_MAUVE_DIM};
    int idx = (syn >= 0 && syn < SYN_COUNT) ? syn : 0;
    *fg = fgs[idx];
    *bg = bgs[idx];
}

static int ensure_cap(int need)
{
    if (need + 1 <= g_cap) {
        return 1;
    }

    if (need > MAX_FILE) {
        return 0;
    }

    int nc = g_cap ? g_cap * 2 : 4096;
    while (nc < need + 1) {
        nc *= 2;
    }

    if (nc > MAX_FILE + 1) {
        nc = MAX_FILE + 1;
    }

    char *nb = (char *)xalloc((size_t)nc);
    if (!nb) {
        return 0;
    }

    if (g_text) {
        if (g_len > 0) {
            memcpy(nb, g_text, (size_t)g_len);
        }

        xfree(g_text);
    }

    nb[g_len] = 0;
    g_text = nb;
    g_cap = nc;
    return 1;
}

/* ----------------------------------------------------------- line index */

static void rebuild_lines(void)
{
    int cnt = 1;
    for (int i = 0; i < g_len; i++) {
        if (g_text[i] == '\n') {
            cnt++;
        }
    }

    if (cnt + 1 > g_lines_cap) {
        int nc = cnt + 64, *nl = (int *)xalloc((size_t)nc * sizeof(int));

        if (nl) {
            xfree(g_lines);
            g_lines = nl;
            g_lines_cap = nc;
        }
    }

    int k = 0;
    g_lines[k++] = 0;
    for (int i = 0; i < g_len && k < g_lines_cap; i++) {
        if (g_text[i] == '\n') {
            g_lines[k++] = i + 1;
        }
    }
    g_nlines = k;
}

static int line_end(int ln) { return ln + 1 < g_nlines ? g_lines[ln + 1] - 1 : g_len; }
static int line_len(int ln) { return line_end(ln) - g_lines[ln]; }

static void pos_to_lc(int pos, int *out_l, int *out_c)
{
    int lo = 0, hi = g_nlines - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (g_lines[mid] <= pos) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    *out_l = lo;
    *out_c = pos - g_lines[lo];
}

static int lc_to_pos(int ln, int col)
{
    if (ln < 0) {
        ln = 0;
    }

    if (ln >= g_nlines) {
        ln = g_nlines - 1;
    }

    int ll = line_len(ln);

    if (col < 0) {
        col = 0;
    }

    if (col > ll) {
        col = ll;
    }

    return g_lines[ln] + col;
}

/* ----------------------------------------------------------- undo / redo */

static void stack_clear(UndoEntry *stk, int *cnt)
{
    for (int i = 0; i < *cnt; i++) {
        xfree(stk[i].data);
    }
    *cnt = 0;
}

static void stack_push(UndoEntry *stk, int *cnt)
{
    if (*cnt == MAX_UNDO) {
        xfree(stk[0].data);
        for (int i = 1; i < MAX_UNDO; i++) {
            stk[i - 1] = stk[i];
        }
        (*cnt)--;
    }

    char *copy = (char *)xalloc((size_t)(g_len + 1));
    if (!copy) {
        return;
    }

    if (g_len > 0) {
        memcpy(copy, g_text, (size_t)g_len);
    }

    copy[g_len] = 0;
    stk[*cnt].data = copy;
    stk[*cnt].len = g_len;
    stk[*cnt].cur = g_cur;
    (*cnt)++;
}

static void clear_undo_redo(void)
{
    g_typing_end = -1;
    stack_clear(g_undo, &g_undo_cnt);
    stack_clear(g_redo, &g_redo_cnt);
}

static void push_undo(void)
{
    g_typing_end = -1;
    stack_clear(g_redo, &g_redo_cnt);
    stack_push(g_undo, &g_undo_cnt);
}

static void apply_history(UndoEntry *from, int *fcnt, UndoEntry *to, int *tcnt, const char *msg)
{
    g_typing_end = -1;

    if (*fcnt <= 0) {
        return;
    }

    UndoEntry u = from[--(*fcnt)];
    if (ensure_cap(u.len)) {
        stack_push(to, tcnt);

        if (u.len > 0) {
            memcpy(g_text, u.data, (size_t)u.len);
        }

        g_len = u.len;
        g_text[g_len] = 0;
        g_cur = u.cur <= g_len ? u.cur : g_len;
        g_sel_anchor = -1;
        g_want_col = -1;
        g_modified = 1;
        rebuild_lines();
        update_find_stats();
        scpy(g_status, msg, sizeof g_status);
    }

    xfree(u.data);
}

/* ----------------------------------------------------------- layout helpers */

static int editor_top(void) { return HEADER_H + (g_bar_mode ? BAR_H : 0); }
static int editor_bottom(void) { return g_ch - STATUS_H; }
static int editor_right(void) { return g_cw - SCROLL_W; }
static int visible_lines(void)
{
    int h = editor_bottom() - editor_top();
    return h > g_line_h ? h / g_line_h : 1;
}
static int visible_cols(void)
{
    int w = editor_right() - GUTTER_W - 12;
    return w > g_char_w ? w / g_char_w : 1;
}

static void clamp_scroll(void)
{
    int max_y = g_nlines - visible_lines();
    if (max_y < 0) {
        max_y = 0;
    }

    if (g_scroll_y < 0) {
        g_scroll_y = 0;
    }

    if (g_scroll_y > max_y) {
        g_scroll_y = max_y;
    }

    if (g_scroll_x < 0) {
        g_scroll_x = 0;
    }
}

static void ensure_caret_visible(void)
{
    int ln, col, vis_y = visible_lines(), vis_x = visible_cols();
    pos_to_lc(g_cur, &ln, &col);

    if (ln < g_scroll_y) {
        g_scroll_y = ln;
    } else if (ln >= g_scroll_y + vis_y) {
        g_scroll_y = ln - vis_y + 1;
    }

    if (col < g_scroll_x) {
        g_scroll_x = col;
    } else if (col >= g_scroll_x + vis_x - 1) {
        g_scroll_x = col - vis_x + 2;
    }

    clamp_scroll();
}

/* Title format preserved: "Edit - <name>" / "Edit - <name> *" */
static void update_title(void)
{
    static char shown_path[sizeof g_path];
    static int shown_mod = -1;
    char title[340];
    int i = 0;

    if (!g_hwnd) {
        return;
    }

    while (g_path[i] && g_path[i] == shown_path[i]) {
        i++;
    }

    if (g_path[i] == shown_path[i] && g_modified == shown_mod) {
        return;
    }

    scpy(shown_path, g_path, sizeof shown_path);
    shown_mod = g_modified;
    sfmt(title, sizeof title, "Edit - %s%s", g_path[0] ? base_name(g_path) : "Untitled",
         g_modified ? " *" : "");
    SetWindowTextA(g_hwnd, title);
}

/* ----------------------------------------------------------- editing ops */

static int has_sel(void) { return g_sel_anchor >= 0 && g_sel_anchor != g_cur; }
static void sel_range(int *a, int *b)
{
    if (g_sel_anchor < g_cur) {
        *a = g_sel_anchor;
        *b = g_cur;
    } else {
        *a = g_cur;
        *b = g_sel_anchor;
    }
}

static void delete_range_no_undo(int a, int b)
{
    if (a < 0) {
        a = 0;
    }

    if (b > g_len) {
        b = g_len;
    }

    if (a >= b) {
        return;
    }

    memmove(g_text + a, g_text + b, (size_t)(g_len - b + 1));
    g_len -= (b - a);
    g_cur = a;
    g_sel_anchor = -1;
    g_modified = 1;
    rebuild_lines();
    update_find_stats();
}

static void delete_range_step(int a, int b)
{
    push_undo();
    delete_range_no_undo(a, b);
    g_want_col = -1;
    ensure_caret_visible();
    update_title();
    refresh();
}

static int insert_bytes_step(const char *s, int n, int new_step)
{
    int a = g_cur, b = g_cur;

    if (n <= 0) {
        return 0;
    }

    if (has_sel()) {
        sel_range(&a, &b);
    }

    if (!ensure_cap(g_len - (b - a) + n)) {
        scpy(g_status, "File size limit reached (512 KB)", sizeof g_status);
        return 0;
    }

    if (new_step) {
        push_undo();
    } else if (g_redo_cnt > 0) {
        stack_clear(g_redo, &g_redo_cnt);
    }

    if (b > a) {
        delete_range_no_undo(a, b);
    }

    memmove(g_text + g_cur + n, g_text + g_cur, (size_t)(g_len - g_cur + 1));
    memcpy(g_text + g_cur, s, (size_t)n);
    g_len += n;
    g_cur += n;
    g_sel_anchor = -1;
    g_want_col = -1;
    g_modified = 1;
    rebuild_lines();
    update_find_stats();
    ensure_caret_visible();
    update_title();
    return 1;
}

static int insert_bytes(const char *s, int n) { return insert_bytes_step(s, n, 1); }

/* Word-grouped typing undo: exact grouping preserved for undo-by-word behavior. */
static void insert_typed(char c)
{
    int join = g_undo_cnt > 0 && g_cur == g_typing_end && !has_sel() &&
               !(c != ' ' && g_typing_last == ' ');
    if (!insert_bytes_step(&c, 1, !join)) {
        return;
    }

    g_typing_end = g_cur;
    g_typing_last = c;
}

static void insert_newline(void)
{
    int ln, col;
    pos_to_lc(g_cur, &ln, &col);
    int ls = g_lines[ln], ind = 0;
    while (ls + ind < g_cur && g_text[ls + ind] == ' ' && ind < 48) {
        ind++;
    }
    char buf[52];
    buf[0] = '\n';
    for (int i = 0; i < ind; i++) {
        buf[1 + i] = ' ';
    }
    insert_bytes(buf, 1 + ind);
}

static void unindent_lines(void)
{
    int ln0, ln1, c0, c1, sel = has_sel(), sa = g_cur, sb = g_cur, any = 0;

    if (sel) {
        sel_range(&sa, &sb);
    }

    pos_to_lc(sa, &ln0, &c0);
    pos_to_lc(sb, &ln1, &c1);

    if (sel && ln1 > ln0 && c1 == 0) {
        ln1--;
    }

    for (int ln = ln0; ln <= ln1; ln++) {
        if (g_lines[ln] < g_len && (g_text[g_lines[ln]] == ' ' || g_text[g_lines[ln]] == '\t')) {
            any = 1;
            break;
        }
    }

    if (!any) {
        return;
    }

    push_undo();
    int orig_cur = g_cur, orig_anc = g_sel_anchor;
    for (int ln = ln1; ln >= ln0; ln--) {
        int ls = g_lines[ln], rm = 0;
        if (ls < g_len && g_text[ls] == '\t') {
            rm = 1;
        } else {
            while (rm < 4 && ls + rm < g_len && g_text[ls + rm] == ' ') {
                rm++;
            }
        }

        if (rm <= 0) {
            continue;
        }

        memmove(g_text + ls, g_text + ls + rm, (size_t)(g_len - (ls + rm) + 1));
        g_len -= rm;

        if (orig_cur > ls) {
            orig_cur = orig_cur >= ls + rm ? orig_cur - rm : ls;
        }

        if (orig_anc > ls) {
            orig_anc = orig_anc >= ls + rm ? orig_anc - rm : ls;
        }
    }
    g_cur = orig_cur;
    g_sel_anchor = sel ? orig_anc : -1;
    g_want_col = -1;
    g_modified = 1;
    rebuild_lines();
    update_find_stats();
    ensure_caret_visible();
    update_title();
}

static int char_cls(char c)
{
    if (c == '\n') {
        return 0;
    }

    if (c == ' ' || c == '\t') {
        return 1;
    }

    return is_id(c) ? 2 : 3;
}

static int word_left_pos(int p)
{
    if (p <= 0) {
        return 0;
    }

    if (g_text[p - 1] == '\n') {
        return p - 1;
    }

    while (p > 0 && char_cls(g_text[p - 1]) == 1) {
        p--;
    }

    if (p > 0 && g_text[p - 1] != '\n') {
        int cls = char_cls(g_text[p - 1]);
        while (p > 0 && char_cls(g_text[p - 1]) == cls) {
            p--;
        }
    }

    return p;
}

static int word_right_pos(int p)
{
    if (p >= g_len) {
        return g_len;
    }

    if (g_text[p] == '\n') {
        return p + 1;
    }

    int cls = char_cls(g_text[p]);
    if (cls >= 2) {
        while (p < g_len && char_cls(g_text[p]) == cls) {
            p++;
        }
    }

    while (p < g_len && char_cls(g_text[p]) == 1) {
        p++;
    }
    return p;
}

static void select_word_at(int p)
{
    if (g_len <= 0) {
        return;
    }

    if (p >= g_len) {
        p = g_len - 1;
    }

    if (p > 0 && (g_text[p] == '\n' || (!is_id(g_text[p]) && is_id(g_text[p - 1])))) {
        p--;
    }

    int cls = char_cls(g_text[p]);
    if (cls == 0) {
        g_sel_anchor = -1;
        g_cur = p;
        return;
    }

    int a = p, b = p + 1;
    while (a > 0 && char_cls(g_text[a - 1]) == cls) {
        a--;
    }
    while (b < g_len && char_cls(g_text[b]) == cls) {
        b++;
    }
    g_sel_anchor = a;
    g_cur = b;
    g_want_col = -1;
}

static void do_copy(int cut)
{
    if (!has_sel()) {
        return;
    }

    int a, b;
    sel_range(&a, &b);
    int n = b - a;
    xfree(g_clip);

    g_clip = (char *)xalloc((size_t)(n + 1));
    if (!g_clip) {
        g_clip_len = 0;
        return;
    }

    memcpy(g_clip, g_text + a, (size_t)n);
    g_clip[n] = 0;
    g_clip_len = n;
    ui_clip_set(g_hwnd, g_clip, n);

    if (cut) {
        push_undo();
        delete_range_no_undo(a, b);
        g_want_col = -1;
        ensure_caret_visible();
        update_title();
        wsprintfA(g_status, "Cut %d bytes", n);
    } else {
        wsprintfA(g_status, "Copied %d bytes", n);
    }
}

static void do_paste(void)
{
    char *tmp = (char *)xalloc(MAX_FILE + 2);
    const char *src = NULL;
    int n = 0;

    if (tmp) {
        int got = ui_clip_get(g_hwnd, tmp, MAX_FILE + 2);
        if (got > MAX_FILE) {
            scpy(g_status, "Clipboard text larger than 512 KB: not pasted", sizeof g_status);
            xfree(tmp);
            return;
        }

        if (got > 0) {
            for (int i = 0; i < got; i++) {
                if (tmp[i] == '\r') {
                    if (i + 1 < got && tmp[i + 1] == '\n') {
                        continue;
                    }

                    tmp[n++] = '\n';
                } else {
                    tmp[n++] = tmp[i];
                }
            }
            src = tmp;
        }
    }

    if (!src && g_clip && g_clip_len > 0) {
        src = g_clip;
        n = g_clip_len;
    }

    if (src && n > 0 && insert_bytes(src, n)) {
        wsprintfA(g_status, "Pasted %d bytes", n);
    }

    xfree(tmp);
}

/* ----------------------------------------------------------- file I/O & native dialogs */

static int confirm_discard(void)
{
    return !g_modified ||
           MessageBoxA(g_hwnd, "Discard unsaved changes?", "Unsaved Changes", MB_YESNO) == IDYES;
}

static void default_dialog_dir(char *out, int cap)
{
    if (g_path[0]) {
        dir_of_path(g_path, out, cap);

        if (out[0]) {
            return;
        }
    }

    DWORD attr = GetFileAttributesA("C:\\Home\\Documents");
    scpy(out,
         (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
             ? "C:\\Home\\Documents"
             : "C:\\",
         cap);
}

static void new_doc(void)
{
    if (!confirm_discard()) {
        return;
    }

    ensure_cap(64);
    g_len = 0;
    g_text[0] = 0;
    g_cur = 0;
    g_sel_anchor = -1;
    g_want_col = -1;
    g_scroll_x = g_scroll_y = g_modified = g_syntax = g_bar_mode = g_bar_focus = 0;
    g_path[0] = 0;
    clear_undo_redo();
    rebuild_lines();
    update_find_stats();
    scpy(g_status, "New document", sizeof g_status);
    update_title();
    refresh();
}

static int load_file(const char *path)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND) {
            scpy(g_path, path, sizeof g_path);
            detect_syntax(g_path);
            sfmt(g_status, sizeof g_status, "New file: %s", base_name(g_path));
            update_title();
            refresh();
            return 0;
        }

        sfmt(g_status, sizeof g_status, "Cannot open %s (error %u)", base_name(path),
             (unsigned)err);
        refresh();
        return 0;
    }

    DWORD hi = 0, lo = GetFileSize(h, &hi);
    if (hi > 0 || lo > MAX_FILE) {
        CloseHandle(h);
        scpy(g_status, "File too large to edit (> 512 KB)", sizeof g_status);
        refresh();
        return 0;
    }

    char *raw = (char *)xalloc((size_t)(lo + 1));
    if (!raw) {
        CloseHandle(h);
        return 0;
    }

    DWORD got = 0;
    if (lo > 0 && !ReadFile(h, raw, lo, &got, NULL)) {
        xfree(raw);
        CloseHandle(h);
        wsprintfA(g_status, "Read error (%u)", (unsigned)GetLastError());
        refresh();
        return 0;
    }

    CloseHandle(h);

    if (!ensure_cap((int)got)) {
        xfree(raw);
        return 0;
    }

    int out = 0;
    for (DWORD i = 0; i < got; i++) {
        char c = raw[i];
        if (c == '\r') {
            if (i + 1 < got && raw[i + 1] == '\n') {
                continue;
            }

            c = '\n';
        } else if (c == 0) {
            c = ' ';
        }

        g_text[out++] = c;
    }
    g_text[out] = 0;
    g_len = out;
    xfree(raw);

    scpy(g_path, path, sizeof g_path);
    detect_syntax(g_path);
    g_cur = 0;
    g_sel_anchor = -1;
    g_want_col = -1;
    g_scroll_x = g_scroll_y = g_modified = 0;
    clear_undo_redo();
    rebuild_lines();
    update_find_stats();
    sfmt(g_status, sizeof g_status, "Opened %s (%d lines)", base_name(g_path), g_nlines);
    update_title();
    refresh();
    return 1;
}

static int save_file(const char *path)
{
    HANDLE h =
        CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wsprintfA(g_status, "Save failed (error %u)", (unsigned)GetLastError());
        refresh();
        return 0;
    }

    DWORD written = 0;
    BOOL ok = (g_len == 0) || WriteFile(h, g_text, (DWORD)g_len, &written, NULL);
    CloseHandle(h);

    if (!ok || (int)written != g_len) {
        wsprintfA(g_status, "Write error (%u)", (unsigned)GetLastError());
        refresh();
        return 0;
    }

    scpy(g_path, path, sizeof g_path);
    detect_syntax(g_path);
    g_modified = 0;
    sfmt(g_status, sizeof g_status, "Saved %s (%d bytes)", base_name(g_path), g_len);
    update_title();
    refresh();
    return 1;
}

static void open_file_dialog(void)
{
    if (!confirm_discard()) {
        return;
    }

    char path[300], init_dir[300];
    path[0] = 0;
    default_dialog_dir(init_dir, sizeof init_dir);
    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = (DWORD)sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter =
        "All Files (*.*)\0*.*\0Code & "
        "Text\0*.c;*.h;*.cpp;*.hpp;*.py;*.txt;*.md;*.json;*.cfg;*.ini;*.cmd;*.bat;*.sh\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = path;
    ofn.nMaxFile = (DWORD)sizeof(path);
    ofn.lpstrInitialDir = init_dir;
    ofn.lpstrTitle = "Open File";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;

    if (GetOpenFileNameA(&ofn) && path[0]) {
        load_file(path);
    }
}

static void save_file_dialog(void)
{
    char path[300], init_dir[300];
    default_dialog_dir(init_dir, sizeof init_dir);
    scpy(path, g_path[0] ? base_name(g_path) : "untitled.txt", sizeof path);
    const char *ext = g_path[0] ? ext_of_path(g_path) : NULL;
    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = (DWORD)sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = "All Files (*.*)\0*.*\0Text Files (*.txt)\0*.txt\0C/C++ "
                      "(*.c;*.h)\0*.c;*.h;*.cpp;*.hpp\0Python (*.py)\0*.py\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = path;
    ofn.nMaxFile = (DWORD)sizeof(path);
    ofn.lpstrInitialDir = init_dir;
    ofn.lpstrTitle = "Save File As";
    ofn.lpstrDefExt = (ext && *ext) ? ext : "txt";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;

    if (GetSaveFileNameA(&ofn) && path[0]) {
        save_file(path);
    }
}

/* ----------------------------------------------------------- Find & Go To */

static int match_ci(int pos, const char *q, int qlen)
{
    if (pos < 0 || pos + qlen > g_len) {
        return 0;
    }

    for (int j = 0; j < qlen; j++) {
        if (ch_up(g_text[pos + j]) != ch_up(q[j])) {
            return 0;
        }
    }
    return 1;
}

static void update_find_stats(void)
{
    g_find_total = g_find_idx = 0;

    if (g_bar_mode != BAR_FIND || g_bar_edit.len <= 0) {
        return;
    }

    int sa = -1, sb = -1;

    if (has_sel()) {
        sel_range(&sa, &sb);
    }

    for (int i = 0; i <= g_len - g_bar_edit.len;) {
        if (match_ci(i, g_bar_buf, g_bar_edit.len)) {
            g_find_total++;

            if (sa == i && sb == i + g_bar_edit.len) {
                g_find_idx = g_find_total;
            }

            i += g_bar_edit.len;
        } else {
            i++;
        }
    }
}

static int find_scan(int start, int dir)
{
    int qlen = g_bar_edit.len, lim = g_len - qlen;
    if (qlen <= 0 || lim < 0) {
        return -1;
    }

    if (dir >= 0) {
        if (start < 0 || start > lim) {
            start = 0;
        }

        for (int i = start; i <= lim; i++) {
            if (match_ci(i, g_bar_buf, qlen)) {
                return i;
            }
        }
        for (int i = 0; i < start && i <= lim; i++) {
            if (match_ci(i, g_bar_buf, qlen)) {
                return i;
            }
        }
    } else {
        if (start > lim) {
            start = lim;
        }

        for (int i = start; i >= 0; i--) {
            if (match_ci(i, g_bar_buf, qlen)) {
                return i;
            }
        }
        for (int i = lim; i > start && i >= 0; i--) {
            if (match_ci(i, g_bar_buf, qlen)) {
                return i;
            }
        }
    }

    return -1;
}

static void find_step(int dir)
{
    int sa = g_cur, sb = g_cur;

    if (has_sel()) {
        sel_range(&sa, &sb);
    }

    int found = find_scan(dir >= 0 ? (has_sel() ? sb : g_cur) : (has_sel() ? sa : g_cur) - 1, dir);
    if (found >= 0) {
        g_sel_anchor = found;
        g_cur = found + g_bar_edit.len;
        ensure_caret_visible();
        update_find_stats();
        sfmt(g_status, sizeof g_status, "Match %d of %d", g_find_idx, g_find_total);
    } else {
        update_find_stats();

        if (g_bar_edit.len > 0) {
            sfmt(g_status, sizeof g_status, "Not found: \"%s\"", g_bar_buf);
        }
    }

    refresh();
}

static void find_live_update(void)
{
    scpy(g_last_find, g_bar_buf, sizeof g_last_find);

    int found = find_scan(g_find_origin, 1);
    if (found >= 0) {
        g_sel_anchor = found;
        g_cur = found + g_bar_edit.len;
        ensure_caret_visible();
    } else {
        g_sel_anchor = -1;
    }

    update_find_stats();
    refresh();
}

static void start_find_bar(void)
{
    if (g_bar_mode == BAR_FIND) {
        g_bar_focus = 1;
        ui_edit_select_all(&g_bar_edit);
        update_find_stats();
        refresh();
        return;
    }

    g_bar_mode = BAR_FIND;
    g_bar_focus = 1;
    g_find_origin = has_sel() ? (g_sel_anchor < g_cur ? g_sel_anchor : g_cur) : g_cur;
    char init[256];
    init[0] = 0;

    if (has_sel()) {
        int a, b, single = 1;
        sel_range(&a, &b);

        if (b - a > 0 && b - a < 64) {
            for (int i = a; i < b; i++) {
                if (g_text[i] == '\n') {
                    single = 0;
                    break;
                }
            }

            if (single) {
                memcpy(init, g_text + a, (size_t)(b - a));
                init[b - a] = 0;
                scpy(g_last_find, init, sizeof g_last_find);
            }
        }
    }

    if (!init[0] && g_last_find[0]) {
        scpy(init, g_last_find, sizeof init);
    }

    ui_edit_init(&g_bar_edit, g_bar_buf, (int)sizeof g_bar_buf, init);
    g_bar_edit.bg = C_BASE;

    if (g_bar_edit.len > 0) {
        ui_edit_select_all(&g_bar_edit);
    }

    update_find_stats();
    refresh();
}

static void start_goto_bar(void)
{
    int ln, col;
    char init[24];
    pos_to_lc(g_cur, &ln, &col);
    g_bar_mode = BAR_GOTO;
    g_bar_focus = 1;
    wsprintfA(init, "%d", ln + 1);
    ui_edit_init(&g_bar_edit, g_bar_buf, 11, init);
    g_bar_edit.digits_only = 1;
    g_bar_edit.bg = C_BASE;
    ui_edit_select_all(&g_bar_edit);
    refresh();
}

static void commit_goto(void)
{
    int num = 0;
    for (int i = 0; i < g_bar_edit.len && is_dig(g_bar_buf[i]); i++) {
        if (num < 1000000) {
            num = num * 10 + (g_bar_buf[i] - '0');
        }
    }
    g_bar_mode = BAR_NONE;
    g_bar_focus = 0;

    if (num >= 1) {
        if (num > g_nlines) {
            num = g_nlines;
        }

        g_cur = g_lines[num - 1];
        g_sel_anchor = -1;
        g_want_col = -1;
        g_scroll_y = num - 1 - visible_lines() / 2;
        clamp_scroll();
        ensure_caret_visible();
        wsprintfA(g_status, "Jumped to line %d", num);
    }

    refresh();
}

/* ----------------------------------------------------------- bracket match */

static int find_matching_bracket(int *out1, int *out2)
{
    static const char pairs[] = "()[]{}";

    if ((g_bar_mode && g_bar_focus) || has_sel() || g_len <= 0) {
        return 0;
    }

    int p = -1, pi = -1;
    for (int try_i = 0; try_i < 2 && p < 0; try_i++) {
        int cand = try_i == 0 ? g_cur : g_cur - 1;
        if (cand < 0 || cand >= g_len) {
            continue;
        }

        for (int k = 0; k < 6; k++) {
            if (g_text[cand] == pairs[k]) {
                p = cand;
                pi = k;
                break;
            }
        }
    }

    if (p < 0) {
        return 0;
    }

    char open = pairs[pi], close = pairs[pi ^ 1];
    int dir = (pi & 1) ? -1 : 1, depth = 1, steps = 0;
    for (int i = p + dir; i >= 0 && i < g_len && steps < 16384; i += dir, steps++) {
        if (g_text[i] == open) {
            depth++;
        } else if (g_text[i] == close && --depth == 0) {
            *out1 = p;
            *out2 = i;
            return 1;
        }
    }
    return 0;
}

/* ----------------------------------------------------------- syntax tint */

static int kw_match(const char *s, int n, const char *const *tbl, int cnt, int ci)
{
    for (int i = 0; i < cnt; i++) {
        int k = 0;
        while (k < n && tbl[i][k]) {
            char a = ci ? ch_up(tbl[i][k]) : tbl[i][k], b = ci ? ch_up(s[k]) : s[k];
            if (a != b) {
                break;
            }

            k++;
        }

        if (k == n && tbl[i][k] == 0) {
            return 1;
        }
    }
    return 0;
}

static int is_kw(const char *s, int n)
{
    static const char *const c_kw[] = {
        "if",    "else",      "for",      "while",    "do",       "switch",  "case",      "default",
        "break", "continue",  "return",   "struct",   "union",    "enum",    "typedef",   "static",
        "const", "volatile",  "extern",   "sizeof",   "goto",     "void",    "char",      "short",
        "int",   "long",      "float",    "double",   "unsigned", "signed",  "inline",    "bool",
        "class", "namespace", "template", "typename", "public",   "private", "protected", "nullptr",
        "true",  "false",     "u8",       "u16",      "u32",      "u64",     "i8",        "i16",
        "i32",   "i64",       "usize",    "BOOL",     "DWORD",    "HWND",    "HDC",       "NULL"};
    static const char *const py_kw[] = {"def",   "class",    "if",     "elif",    "else", "for",
                                        "while", "in",       "return", "import",  "from", "as",
                                        "yield", "try",      "except", "finally", "with", "pass",
                                        "break", "continue", "and",    "or",      "not",  "lambda",
                                        "async", "await",    "True",   "False",   "None", "self"};
    static const char *const bat_kw[] = {
        "echo",   "set",      "if",       "else",  "for",      "in",      "do",     "goto", "call",
        "exit",   "cd",       "dir",      "copy",  "del",      "mkdir",   "rmdir",  "type", "cls",
        "pause",  "setlocal", "endlocal", "not",   "exist",    "defined", "then",   "fi",   "done",
        "export", "case",     "esac",     "while", "function", "local",   "return", "shift"};
    static const char *const cfg_kw[] = {"true", "false", "null", "yes", "no", "on", "off"};

    if (g_syntax == SYN_C) {
        return kw_match(s, n, c_kw, (int)(sizeof(c_kw) / sizeof(c_kw[0])), 0);
    }

    if (g_syntax == SYN_PY) {
        return kw_match(s, n, py_kw, (int)(sizeof(py_kw) / sizeof(py_kw[0])), 0);
    }

    if (g_syntax == SYN_BAT) {
        return kw_match(s, n, bat_kw, (int)(sizeof(bat_kw) / sizeof(bat_kw[0])), 1);
    }

    if (g_syntax == SYN_CFG) {
        return kw_match(s, n, cfg_kw, (int)(sizeof(cfg_kw) / sizeof(cfg_kw[0])), 1);
    }

    return 0;
}

/* ----------------------------------------------------------- back buffer */

static HDC g_bb_dc;
static HBITMAP g_bb_bmp;
static HGDIOBJ g_bb_old_bmp, g_bb_old_font;
static HFONT g_bb_font;
static int g_bb_w, g_bb_h;
static COLORREF g_bb_text;
static U64 g_sig_frame, g_sig_toolbar, g_sig_bar, g_sig_rows, g_sig_sb, g_sig_status;
static U64 *g_sig_row;
static int g_sig_row_cap;

#define SIG_INIT 0xCBF29CE484222325ull

static U64 sig_bytes(U64 h, const char *s, int n)
{
    while (n-- > 0) {
        h ^= (unsigned char)*s++;
        h *= 0x100000001B3ull;
    }
    return h;
}
static U64 sig_int(U64 h, int v) { return sig_bytes(h, (const char *)&v, (int)sizeof v); }
static void set_text(COLORREF c)
{
    if (c != g_bb_text) {
        SetTextColor(g_bb_dc, c);
        g_bb_text = c;
    }
}
static void set_font(HFONT f)
{
    if (f != g_bb_font) {
        SelectObject(g_bb_dc, f);
        g_bb_font = f;
    }
}

static void bb_free(void)
{
    if (!g_bb_dc) {
        return;
    }

    SelectObject(g_bb_dc, g_bb_old_font);
    SelectObject(g_bb_dc, g_bb_old_bmp);
    DeleteObject(g_bb_bmp);
    DeleteDC(g_bb_dc);
    g_bb_dc = NULL;
    g_bb_bmp = NULL;
    g_bb_font = NULL;
    g_bb_w = g_bb_h = 0;
}

static int bb_ensure(void)
{
    HDC ref;

    if (g_bb_dc && g_bb_w == g_cw && g_bb_h == g_ch) {
        return 1;
    }

    bb_free();

    if (g_cw <= 0 || g_ch <= 0 || !(ref = GetDC(g_hwnd))) {
        return 0;
    }

    g_bb_dc = CreateCompatibleDC(ref);
    g_bb_bmp = g_bb_dc ? CreateCompatibleBitmap(ref, g_cw, g_ch) : NULL;
    ReleaseDC(g_hwnd, ref);

    if (!g_bb_bmp) {
        if (g_bb_dc) {
            DeleteDC(g_bb_dc);
        }

        g_bb_dc = NULL;
        return 0;
    }

    g_bb_old_bmp = SelectObject(g_bb_dc, g_bb_bmp);
    g_bb_old_font = SelectObject(g_bb_dc, g_font_mono);
    g_bb_font = g_font_mono;
    SetBkMode(g_bb_dc, TRANSPARENT);
    g_bb_text = CLR_INVALID;
    g_bb_w = g_cw;
    g_bb_h = g_ch;
    g_sig_frame = 0;
    return 1;
}

static int dec_str(char *dst, unsigned v)
{
    char tmp[12];
    int n = 0, k = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) {
        dst[k++] = tmp[--n];
    }
    dst[k] = 0;
    return k;
}

/* ----------------------------------------------------------- vector icons */

static void draw_line(HDC dc, int x0, int y0, int x1, int y1, COLORREF col, int w)
{
    HGDIOBJ old = SelectObject(dc, ui_pen(col, w));
    MoveToEx(dc, x0, y0, NULL);
    LineTo(dc, x1, y1);
    SelectObject(dc, old);
}

static void draw_btn_icon(HDC dc, int id, int cx, int cy, COLORREF col)
{
    HGDIOBJ op, ob;
    switch (id) {
    case ID_NEW:
        frame_r(dc, cx - 4, cy - 5, cx + 5, cy + 6, col);
        fill_r(dc, cx - 2, cy - 1, cx + 3, cy, col);
        fill_r(dc, cx - 2, cy + 2, cx + 2, cy + 3, col);
        break;
    case ID_OPEN:
        fill_r(dc, cx - 5, cy - 4, cx, cy - 2, col);
        frame_r(dc, cx - 5, cy - 3, cx + 6, cy + 5, col);
        break;
    case ID_SAVE:
    case ID_SAVEAS:
        frame_r(dc, cx - 5, cy - 5, cx + 6, cy + 6, col);
        fill_r(dc, cx - 2, cy - 4, cx + 3, cy - 1, col);
        frame_r(dc, cx - 3, cy + 1, cx + 4, cy + 5, col);

        if (id == ID_SAVEAS) {
            fill_r(dc, cx + 3, cy - 4, cx + 5, cy - 2, col);
        }

        break;
    case ID_UNDO:
    case ID_REDO: {
        int s = id == ID_UNDO ? 1 : -1;
        draw_line(dc, cx - 4 * s, cy - 1, cx + 2 * s, cy - 1, col, 1);
        draw_line(dc, cx + 2 * s, cy - 1, cx + 4 * s, cy + 1, col, 1);
        draw_line(dc, cx + 4 * s, cy + 1, cx + 2 * s, cy + 4, col, 1);
        draw_line(dc, cx + 2 * s, cy + 4, cx - 2 * s, cy + 4, col, 1);
        draw_line(dc, cx - 4 * s, cy - 1, cx - 1 * s, cy - 4, col, 1);
        draw_line(dc, cx - 4 * s, cy - 1, cx - 1 * s, cy + 2, col, 1);
        break;
    }
    case ID_FIND:
        op = SelectObject(dc, ui_pen(col, 1));
        ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Ellipse(dc, cx - 5, cy - 5, cx + 3, cy + 3);
        MoveToEx(dc, cx + 2, cy + 2, NULL);
        LineTo(dc, cx + 6, cy + 6);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        break;
    case ID_GOTO:
        draw_line(dc, cx - 4, cy - 3, cx + 4, cy - 3, col, 1);
        draw_line(dc, cx - 4, cy + 3, cx + 4, cy + 3, col, 1);
        draw_line(dc, cx - 4, cy, cx + 3, cy, col, 1);
        draw_line(dc, cx + 1, cy - 2, cx + 3, cy, col, 1);
        draw_line(dc, cx + 1, cy + 2, cx + 3, cy, col, 1);
        break;
    }
}

/* ----------------------------------------------------------- header & bars */

static void build_header_layout(HDC dc)
{
    set_font(g_font_ui);
    g_nbtns = 0;
    g_div1_x = g_div2_x = 0;
    memset(&g_path_pill, 0, sizeof g_path_pill);

    int y = 9, bh = 30, rx = g_cw - 12;
    const char *slbl = syntax_label(g_syntax);

    int syn_w = ui_text_w(dc, slbl, g_ui_w) + 20;
    if (syn_w < 54) {
        syn_w = 54;
    }

    if (rx - syn_w > 120) {
        rx -= syn_w;
        ui_btn_add(g_btns, &g_nbtns, 16, rx, y, syn_w, bh, ID_SYNTAX, slbl, 1, 0);
        rx -= 8;
    }

    int x = 12, gap = 4;
    struct {
        int id;
        const char *lbl;
        int en, act;
    } items[] = {
        {ID_NEW, "New", 1, 0},
        {ID_OPEN, "Open", 1, 0},
        {ID_SAVE, "Save", 1, 0},
        {ID_SAVEAS, "Save As", 1, 0},
        {0, NULL, 0, 0},
        {ID_UNDO, "Undo", g_undo_cnt > 0, 0},
        {ID_REDO, "Redo", g_redo_cnt > 0, 0},
        {ID_FIND, "Find", 1, g_bar_mode == BAR_FIND},
        {ID_GOTO, "Go To", 1, g_bar_mode == BAR_GOTO},
    };
    for (int i = 0; i < (int)(sizeof(items) / sizeof(items[0])); i++) {
        if (!items[i].id) {
            if (x + 12 < rx) {
                g_div1_x = x + 3;
                x += 10;
            }

            continue;
        }

        int bw = ui_text_w(dc, items[i].lbl, g_ui_w) + 30;
        if (x + bw > rx - 6) {
            break;
        }

        ui_btn_add(g_btns, &g_nbtns, 16, x, y, bw, bh, items[i].id, items[i].lbl, items[i].en,
                   items[i].act);
        x += bw + gap;
    }

    if (g_cw >= 960) {
        int cw = ui_text_w(dc, "Cut", g_ui_w) + 16;
        int pw = ui_text_w(dc, "Copy", g_ui_w) + 16;

        int vw = ui_text_w(dc, "Paste", g_ui_w) + 16;
        if (x + 10 + cw + gap + pw + gap + vw + 130 <= rx) {
            g_div2_x = x + 3;
            x += 10;
            int sel = has_sel(), can_p = g_clip_len > 0 || IsClipboardFormatAvailable(CF_TEXT);
            ui_btn_add(g_btns, &g_nbtns, 16, x, y, cw, bh, ID_CUT, "Cut", sel, 0);
            x += cw + gap;
            ui_btn_add(g_btns, &g_nbtns, 16, x, y, pw, bh, ID_COPY, "Copy", sel, 0);
            x += pw + gap;
            ui_btn_add(g_btns, &g_nbtns, 16, x, y, vw, bh, ID_PASTE, "Paste", can_p, 0);
            x += vw + gap;
        }
    }

    if (rx - (x + 8) >= 72) {
        g_path_pill.left = x + 8;
        g_path_pill.top = y;
        g_path_pill.right = rx;
        g_path_pill.bottom = y + bh;
    }
}

static void draw_header(HDC dc)
{
    build_header_layout(dc);
    set_font(g_font_ui);
    fill_r(dc, 0, 0, g_cw, HEADER_H - 1, C_MANTLE);
    fill_r(dc, 0, HEADER_H - 1, g_cw, HEADER_H, C_SURFACE0);

    if (g_div1_x > 0) {
        fill_r(dc, g_div1_x, 14, g_div1_x + 1, HEADER_H - 14, C_SURFACE1);
    }

    if (g_div2_x > 0) {
        fill_r(dc, g_div2_x, 14, g_div2_x + 1, HEADER_H - 14, C_SURFACE1);
    }

    for (int i = 0; i < g_nbtns; i++) {
        const UiBtn *b = &g_btns[i];
        int hov = (i == g_hover_btn) && b->enabled;
        int cy = (b->r.top + b->r.bottom) / 2;

        if (b->id == ID_SYNTAX) {
            COLORREF sfg, sbg;
            syntax_colors(g_syntax, &sfg, &sbg);
            round_r(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, hov ? C_SURFACE1 : sbg,
                    hov ? C_LAVENDER : sfg);
            set_font(g_font_ui_bold);
            ui_draw_center(dc, &b->r, g_ui_h, b->label, sfg);
            set_font(g_font_ui);
            continue;
        }

        int warm_save = (b->id == ID_SAVE && g_modified);
        COLORREF bg = b->active   ? (hov ? C_LAVENDER : C_BLUE)
                      : warm_save ? (hov ? RGB(94, 80, 50) : C_YELLOW_DIM)
                                  : (hov ? C_SURFACE1 : C_SURFACE0);
        COLORREF bd = warm_save ? C_YELLOW : (hov ? C_SURFACE2 : C_SURFACE1);
        COLORREF fg =
            b->active ? C_CRUST : (warm_save ? C_YELLOW : (b->enabled ? C_TEXT : C_OVERLAY0));

        if (b->active) {
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, bg);
        } else {
            round_r(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, bg, bd);
        }

        if (b->id == ID_CUT || b->id == ID_COPY || b->id == ID_PASTE) {
            ui_draw_center(dc, &b->r, g_ui_h, b->label, fg);
        } else {
            draw_btn_icon(dc, b->id, b->r.left + 13, cy, fg);
            int ty = b->r.top + ((b->r.bottom - b->r.top) - g_ui_h) / 2;

            if (b->active || warm_save) {
                set_font(g_font_ui_bold);
            }

            SetTextColor(dc, fg);
            TextOutA(dc, b->r.left + 23, ty, b->label, mlen(b->label));

            if (b->active || warm_save) {
                set_font(g_font_ui);
            }
        }
    }

    /* Recessed file path pill: parent path dimmed + bold filename + amber dot */
    if (g_path_pill.right > g_path_pill.left) {
        round_r(dc, g_path_pill.left, g_path_pill.top, g_path_pill.right, g_path_pill.bottom, 6,
                C_CRUST, C_SURFACE1);
        int px = g_path_pill.left + 10, pr = g_path_pill.right - 10;
        int ty = g_path_pill.top + ((g_path_pill.bottom - g_path_pill.top) - g_ui_h) / 2;
        int cy = (g_path_pill.top + g_path_pill.bottom) / 2;
        int avail = pr - px, dot_w = g_modified ? 14 : 0;
        const char *name = g_path[0] ? base_name(g_path) : "Untitled";
        char parent[300];
        parent[0] = 0;

        if (g_path[0]) {
            int plen = (int)(name - g_path);
            if (plen > 0) {
                if (plen >= (int)sizeof(parent)) {
                    plen = (int)sizeof(parent) - 1;
                }

                memcpy(parent, g_path, (size_t)plen);
                parent[plen] = 0;
            }
        }

        set_font(g_font_ui_bold);
        int nw = ui_text_w(dc, name, g_ui_w);
        set_font(g_font_ui);
        int pw = parent[0] ? ui_text_w(dc, parent, g_ui_w) : 0;
        int cur_x = px;

        if (parent[0] && pw + nw + dot_w <= avail) {
            SetTextColor(dc, C_OVERLAY1);
            TextOutA(dc, cur_x, ty, parent, mlen(parent));
            cur_x += pw;
        } else if (parent[0] && avail - nw - dot_w >= 44) {
            int max_pw = avail - nw - dot_w;
            ui_draw_ellipsis(dc, cur_x, ty, max_pw, parent, C_OVERLAY1);
            cur_x += max_pw;
        }

        int max_nw = pr - dot_w - cur_x;
        if (max_nw > 8) {
            set_font(g_font_ui_bold);
            ui_draw_ellipsis(dc, cur_x, ty, max_nw, name, g_path[0] ? C_TEXT : C_SUBTEXT);
            set_font(g_font_ui);
            cur_x += nw < max_nw ? nw : max_nw;
        }

        if (g_modified && cur_x + 10 <= pr + 2) {
            round_fill(dc, cur_x + 6, cy - 3, cur_x + 13, cy + 4, 3, C_YELLOW);
        }
    }

    g_bb_text = CLR_INVALID;
}

static void build_bar_layout(HDC dc)
{
    set_font(g_font_ui);
    g_nbar_btns = 0;
    memset(&g_bar_input, 0, sizeof g_bar_input);

    if (!g_bar_mode) {
        return;
    }

    int iy0 = HEADER_H + 5, iy1 = HEADER_H + BAR_H - 5, ih = iy1 - iy0, rx = g_cw - 12;
    rx -= 24;
    ui_btn_add(g_bar_btns, &g_nbar_btns, 4, rx, iy0, 24, ih, ID_BAR_CLOSE, "x", 1, 0);
    rx -= 6;

    if (g_bar_mode == BAR_FIND) {
        int nw = ui_text_w(dc, "Next", g_ui_w) + 18, pw = ui_text_w(dc, "Prev", g_ui_w) + 18;
        rx -= nw;
        ui_btn_add(g_bar_btns, &g_nbar_btns, 4, rx, iy0, nw, ih, ID_FIND_NEXT, "Next",
                   g_bar_edit.len > 0, 0);
        rx -= 4 + pw;
        ui_btn_add(g_bar_btns, &g_nbar_btns, 4, rx, iy0, pw, ih, ID_FIND_PREV, "Prev",
                   g_bar_edit.len > 0, 0);

        int ix0 = 32 + ui_text_w(dc, "Find", g_ui_w) + 10, ix1 = rx - 114;
        if (ix1 > ix0 + 320) {
            ix1 = ix0 + 320;
        }

        if (ix1 < ix0 + 100) {
            ix1 = rx - 18;
        }

        g_bar_input.left = ix0;
        g_bar_input.top = iy0;
        g_bar_input.right = ix1;
        g_bar_input.bottom = iy1;
    } else {
        int gw = ui_text_w(dc, "Go", g_ui_w) + 22;
        rx -= gw;
        ui_btn_add(g_bar_btns, &g_nbar_btns, 4, rx, iy0, gw, ih, ID_GOTO_GO, "Go", 1, 1);
        int ix0 = 12 + ui_text_w(dc, "Go to line:", g_ui_w) + 10, ix1 = ix0 + 140;

        if (ix1 > rx - 70) {
            ix1 = rx - 18;
        }

        if (ix1 < ix0 + 60) {
            ix1 = ix0 + 60;
        }

        g_bar_input.left = ix0;
        g_bar_input.top = iy0;
        g_bar_input.right = ix1;
        g_bar_input.bottom = iy1;
    }
}

static void draw_bar(HDC dc)
{
    build_bar_layout(dc);
    set_font(g_font_ui);
    int by0 = HEADER_H, by1 = HEADER_H + BAR_H, cy = (by0 + by1) / 2,
        ty = by0 + (BAR_H - g_ui_h) / 2;
    fill_r(dc, 0, by0, g_cw, by1 - 1, C_CRUST);
    fill_r(dc, 0, by1 - 1, g_cw, by1, C_SURFACE0);

    if (g_bar_mode == BAR_FIND) {
        draw_btn_icon(dc, ID_FIND, 20, cy, C_BLUE);
        SetTextColor(dc, C_SUBTEXT);
        TextOutA(dc, 32, ty, "Find", 4);
    } else {
        SetTextColor(dc, C_SUBTEXT);
        TextOutA(dc, 12, ty, "Go to line:", 11);
    }

    if (g_bar_input.right > g_bar_input.left + 20) {
        ui_edit_draw(dc, g_font_ui, g_ui_h, &g_bar_edit, &g_bar_input, g_bar_focus,
                     g_bar_mode == BAR_FIND ? "Search in document..." : "Line number", 0);
        g_bb_font = g_font_ui;
        g_bb_text = CLR_INVALID;
    }

    int info_x = g_bar_input.right + 12;

    int info_r = g_nbar_btns > 0 ? g_bar_btns[g_nbar_btns - 1].r.left - 8 : g_cw - 12;
    if (info_r - info_x >= 44) {
        char info[64];
        COLORREF ic = C_OVERLAY1;

        if (g_bar_mode == BAR_FIND) {
            if (g_bar_edit.len == 0) {
                scpy(info, "Enter=Next  Shift+Enter=Prev", sizeof info);
                ic = C_OVERLAY0;
            } else if (!g_find_total) {
                scpy(info, "No matches", sizeof info);
                ic = C_RED;
            } else if (g_find_idx > 0) {
                sfmt(info, sizeof info, "%d of %d", g_find_idx, g_find_total);
                ic = C_YELLOW;
            } else {
                sfmt(info, sizeof info, "%d match%s", g_find_total, g_find_total == 1 ? "" : "es");
                ic = C_SUBTEXT;
            }
        } else {
            sfmt(info, sizeof info, "1 - %d  (Enter to jump)", g_nlines);
        }

        ui_draw_ellipsis(dc, info_x, ty, info_r - info_x, info, ic);
    }

    for (int i = 0; i < g_nbar_btns; i++) {
        const UiBtn *b = &g_bar_btns[i];
        int hov = (i == g_hover_bar) && b->enabled;

        if (b->id == ID_BAR_CLOSE) {
            if (hov) {
                round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 5, C_SURFACE1);
            }

            ui_draw_center(dc, &b->r, g_ui_h, "x", hov ? C_TEXT : C_OVERLAY1);
        } else if (b->active) {
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                       hov ? C_LAVENDER : C_BLUE);
            set_font(g_font_ui_bold);
            ui_draw_center(dc, &b->r, g_ui_h, b->label, C_CRUST);
            set_font(g_font_ui);
        } else {
            round_r(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                    hov ? C_SURFACE1 : C_SURFACE0, hov ? C_SURFACE2 : C_SURFACE1);
            ui_draw_center(dc, &b->r, g_ui_h, b->label, b->enabled ? C_TEXT : C_OVERLAY0);
        }
    }
    g_bb_text = CLR_INVALID;
}

/* ----------------------------------------------------------- code painting */

static void text_run(HDC dc, int x0, int ty, const char *s, int sx, int c0, int c1, COLORREF col)
{
    set_text(col);
    TextOutA(dc, x0 + (c0 - sx) * g_char_w, ty, s + c0, c1 - c0);
}

static void draw_line_text(HDC dc, int ln, int x0, int y, int max_cols)
{
    int ls = g_lines[ln], ll = line_end(ln) - ls, sx = g_scroll_x;

    if (sx >= ll) {
        return;
    }

    const char *s = g_text + ls;
    int ty = y + (g_line_h - g_char_h) / 2, show = ll - sx;

    if (show > max_cols) {
        show = max_cols;
    }

    if (g_syntax == SYN_NONE) {
        text_run(dc, x0, ty, s, sx, sx, sx + show, C_TEXT);
        return;
    }

    int lead = 0;
    while (lead < ll && (s[lead] == ' ' || s[lead] == '\t')) {
        lead++;
    }

    if (g_syntax == SYN_MD && lead < ll) {
        if (s[lead] == '#') {
            text_run(dc, x0, ty, s, sx, sx, sx + show, C_BLUE);
            return;
        }

        if (s[lead] == '>') {
            text_run(dc, x0, ty, s, sx, sx, sx + show, C_OVERLAY1);
            return;
        }

        if (lead + 2 < ll && s[lead] == '`' && s[lead + 1] == '`' && s[lead + 2] == '`') {
            text_run(dc, x0, ty, s, sx, sx, sx + show, C_PEACH);
            return;
        }
    }

    if (g_syntax == SYN_CFG && lead < ll && s[lead] == '[') {
        text_run(dc, x0, ty, s, sx, sx, sx + show, C_BLUE);
        return;
    }

    int in_pre = (g_syntax == SYN_C && lead < ll && s[lead] == '#'), cfg_eq = -1;

    if (g_syntax == SYN_CFG) {
        for (int k = lead; k < ll; k++) {
            if (s[k] == '=' || s[k] == ':') {
                cfg_eq = k;
                break;
            }

            if (s[k] == '"' || s[k] == '#' || s[k] == ';') {
                break;
            }
        }
    }

    int i = 0, r0 = 0, r1 = 0;
    COLORREF rcol = C_TEXT;
    while (i < ll) {
        int start = i;
        COLORREF col = C_TEXT;

        if (g_syntax == SYN_MD) {
            if (i == lead && i + 1 < ll && (s[i] == '-' || s[i] == '*' || s[i] == '+') &&
                s[i + 1] == ' ') {
                i++;
                col = C_PEACH;
            } else if (s[i] == '`') {
                i++;
                while (i < ll && s[i] != '`') {
                    i++;
                }

                if (i < ll) {
                    i++;
                }

                col = C_GREEN;
            } else if (i + 1 < ll && s[i] == '*' && s[i + 1] == '*') {
                i += 2;
                while (i + 1 < ll && !(s[i] == '*' && s[i + 1] == '*')) {
                    i++;
                }
                i = i + 1 < ll ? i + 2 : ll;
                col = C_YELLOW;
            } else if (s[i] == '[' || s[i] == ']' || s[i] == '(' || s[i] == ')') {
                i++;
                col = C_TEAL;
            } else if (s[i] == ' ') {
                while (i < ll && s[i] == ' ') {
                    i++;
                }

                if (r1 > r0 && r1 == start) {
                    r1 = i < sx + max_cols ? i : sx + max_cols;
                }

                continue;
            } else {
                i++;
            }
        } else if ((g_syntax == SYN_C && i + 1 < ll && s[i] == '/' && s[i + 1] == '/') ||
                   (g_syntax == SYN_PY && s[i] == '#') ||
                   (g_syntax == SYN_CFG && (s[i] == '#' || s[i] == ';' ||
                                            (i + 1 < ll && s[i] == '/' && s[i + 1] == '/'))) ||
                   (g_syntax == SYN_BAT &&
                    (s[i] == '#' || (i + 1 < ll && s[i] == ':' && s[i + 1] == ':') ||
                     (i == lead && i + 3 <= ll && ch_up(s[i]) == 'R' && ch_up(s[i + 1]) == 'E' &&
                      ch_up(s[i + 2]) == 'M' &&
                      (i + 3 == ll || s[i + 3] == ' ' || s[i + 3] == '\t'))))) {
            i = ll;
            col = C_OVERLAY1;
        } else if (g_syntax == SYN_C && i + 1 < ll && s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < ll && !(s[i] == '*' && s[i + 1] == '/')) {
                i++;
            }
            i = i + 1 < ll ? i + 2 : ll;
            col = C_OVERLAY1;
        } else if (s[i] == '"' || (s[i] == '\'' && g_syntax != SYN_CFG)) {
            char q = s[i++];
            while (i < ll && s[i] != q) {
                if (s[i] == '\\' && i + 1 < ll) {
                    i++;
                }

                i++;
            }

            if (i < ll) {
                i++;
            }

            col = C_GREEN;

            if (g_syntax == SYN_CFG) {
                int k = i;
                while (k < ll && s[k] == ' ') {
                    k++;
                }

                if (k < ll && s[k] == ':') {
                    col = C_TEAL;
                }
            }
        } else if ((in_pre && s[i] == '#') || (g_syntax == SYN_PY && i == lead && s[i] == '@')) {
            i++;
            while (i < ll && is_id(s[i])) {
                i++;
            }
            col = C_PEACH;
        } else if (g_syntax == SYN_BAT && (s[i] == '%' || s[i] == '$')) {
            char m = s[i++];
            while (i < ll && (is_id(s[i]) || (m == '$' && (s[i] == '{' || s[i] == '}')))) {
                i++;
            }

            if (m == '%' && i < ll && s[i] == '%') {
                i++;
            }

            col = C_TEAL;
        } else if (g_syntax == SYN_CFG && cfg_eq > 0 && i == lead) {
            i = cfg_eq;
            col = C_TEAL;
        } else if (is_id1(s[i])) {
            i++;
            while (i < ll && is_id(s[i])) {
                i++;
            }
            col = is_kw(s + start, i - start) ? C_MAUVE : C_TEXT;
        } else if (is_dig(s[i])) {
            i++;
            while (i < ll && (is_id(s[i]) || s[i] == '.')) {
                i++;
            }
            col = C_PEACH;
        } else if (s[i] == ' ') {
            while (i < ll && s[i] == ' ') {
                i++;
            }

            if (r1 > r0 && r1 == start) {
                r1 = i < sx + max_cols ? i : sx + max_cols;
            }

            continue;
        } else {
            i++;
            col = (s[start] == '(' || s[start] == ')' || s[start] == '{' || s[start] == '}' ||
                   s[start] == '[' || s[start] == ']')
                      ? C_YELLOW
                      : C_SUBTEXT;
        }

        int v0 = start > sx ? start : sx, v1 = i < sx + max_cols ? i : sx + max_cols;
        if (v1 <= v0) {
            continue;
        }

        if (r1 > r0 && r1 == v0 && rcol == col) {
            r1 = v1;
            continue;
        }

        if (r1 > r0) {
            text_run(dc, x0, ty, s, sx, r0, r1, rcol);
        }

        r0 = v0;
        r1 = v1;
        rcol = col;
    }

    if (r1 > r0) {
        text_run(dc, x0, ty, s, sx, r0, r1, rcol);
    }
}

typedef struct RowView {
    int ln, cur, c0, c1, cc, bcol1, bcol2;
} RowView;

static void row_view(int row, int cur_ln, int cur_col, int sel, int sa, int sb, int has_brk,
                     int brk1, int brk2, int vcols, RowView *v)
{
    int ln = g_scroll_y + row;
    v->ln = ln < g_nlines ? ln : -1;
    v->cur = ln == cur_ln;
    v->c0 = v->c1 = 0;
    v->cc = v->bcol1 = v->bcol2 = -1;

    if (v->ln < 0) {
        return;
    }

    int ls = g_lines[ln], le = line_end(ln);
    if (sel && sb > ls && sa <= le) {
        v->c0 = (sa > ls ? sa - ls : 0) - g_scroll_x;
        v->c1 = (sb < le ? sb - ls : (le - ls + (sb > le ? 1 : 0))) - g_scroll_x;

        if (v->c0 < 0) {
            v->c0 = 0;
        }

        if (v->c1 > vcols + 1) {
            v->c1 = vcols + 1;
        }
    }

    if (has_brk) {
        if (brk1 >= ls && brk1 < le) {
            int bc = brk1 - ls - g_scroll_x;
            if (bc >= 0 && bc <= vcols) {
                v->bcol1 = bc;
            }
        }

        if (brk2 >= ls && brk2 < le) {
            int bc = brk2 - ls - g_scroll_x;
            if (bc >= 0 && bc <= vcols) {
                v->bcol2 = bc;
            }
        }
    }

    if (v->cur && !(g_bar_mode && g_bar_focus) && cur_col - g_scroll_x >= 0 &&
        cur_col - g_scroll_x <= vcols + 1) {
        v->cc = cur_col - g_scroll_x;
    }
}

static U64 row_sig(const RowView *v, int sel)
{
    U64 h = sig_int(SIG_INIT, v->ln);

    if (v->ln < 0) {
        return h;
    }

    h = sig_int(sig_int(sig_int(sig_int(h, v->cur && !sel), v->cur), v->c1 > v->c0 ? v->c0 : 0),
                v->c1 > v->c0 ? v->c1 : 0);
    h = sig_int(sig_int(sig_int(h, v->cc), v->bcol1), v->bcol2);
    return sig_bytes(h, g_text + g_lines[v->ln], line_len(v->ln));
}

static void draw_row(HDC dc, int y, int eright, int vcols, const RowView *v, int sel, int sa,
                     int sb)
{
    set_font(g_font_mono);
    fill_r(dc, 0, y, GUTTER_W - 1, y + g_line_h, C_MANTLE);
    fill_r(dc, GUTTER_W - 1, y, GUTTER_W, y + g_line_h, C_SURFACE0);
    fill_r(dc, GUTTER_W, y, eright, y + g_line_h, v->cur && !sel ? C_ROWCUR : C_BASE);

    if (v->ln < 0) {
        return;
    }

    int x0 = GUTTER_W + 8;

    if (g_bar_mode == BAR_FIND && g_bar_edit.len > 0) {
        int qlen = g_bar_edit.len;
        int ls = g_lines[v->ln], le = line_end(v->ln);
        for (int pos = ls; pos <= le - qlen;) {
            if (match_ci(pos, g_bar_buf, qlen)) {
                int mc0 = (pos - ls) - g_scroll_x, mc1 = (pos + qlen - ls) - g_scroll_x;
                if (mc0 < 0) {
                    mc0 = 0;
                }

                if (mc1 > vcols + 1) {
                    mc1 = vcols + 1;
                }

                if (mc1 > mc0) {
                    fill_r(dc, x0 + mc0 * g_char_w, y + 1, x0 + mc1 * g_char_w, y + g_line_h - 1,
                           (sel && pos == sa && pos + qlen == sb) ? C_FINDACT : C_FINDBG);
                }

                pos += qlen;
            } else {
                pos++;
            }
        }
    }

    if (v->c1 > v->c0) {
        fill_r(dc, x0 + v->c0 * g_char_w, y, x0 + v->c1 * g_char_w, y + g_line_h, C_SELBG);
    }

    if (v->bcol1 >= 0) {
        fill_r(dc, x0 + v->bcol1 * g_char_w, y + 1, x0 + (v->bcol1 + 1) * g_char_w,
               y + g_line_h - 1, C_SURFACE2);
    }

    if (v->bcol2 >= 0) {
        fill_r(dc, x0 + v->bcol2 * g_char_w, y + 1, x0 + (v->bcol2 + 1) * g_char_w,
               y + g_line_h - 1, C_SURFACE2);
    }

    char num[12];
    int nl = dec_str(num, (unsigned)v->ln + 1);
    set_text(v->cur ? C_LAVENDER : C_OVERLAY0);
    TextOutA(dc, GUTTER_W - 10 - nl * g_char_w, y + (g_line_h - g_char_h) / 2, num, nl);
    draw_line_text(dc, v->ln, x0, y, vcols + 1);

    if (v->cc >= 0) {
        int cx = x0 + v->cc * g_char_w;
        fill_r(dc, cx, y + 2, cx + 2, y + g_line_h - 2, C_BLUE);
    }
}

static void draw_scrollbar(HDC dc, int etop, int ebot, int eright, int vis)
{
    fill_r(dc, eright, etop, g_cw, ebot, C_MANTLE);

    if (g_nlines > vis) {
        int sbh = ebot - etop, th = sbh * vis / g_nlines;

        if (th < 28) {
            th = 28;
        }

        int max_s = g_nlines - vis, ty = etop + (max_s > 0 ? (sbh - th) * g_scroll_y / max_s : 0);
        round_fill(dc, eright + 2, ty + 2, g_cw - 2, ty + th - 2, 3,
                   g_sb_drag ? C_BLUE : (g_sb_hover ? C_LAVENDER : C_SURFACE2));
    }
}

static void draw_status(HDC dc, int ebot, int cur_ln, int cur_col, int sel_len)
{
    set_font(g_font_ui);
    fill_r(dc, 0, ebot, g_cw, ebot + 1, C_SURFACE0);
    fill_r(dc, 0, ebot + 1, g_cw, g_ch, C_MANTLE);
    int sty = ebot + (STATUS_H - g_ui_h) / 2;

    const char *sright = "Spaces: 4   LF";
    int rw = ui_text_w(dc, sright, g_ui_w), rlimit = g_cw - 14 - rw - 16;

    if (rlimit > 160) {
        ui_draw_right(dc, g_cw - 14, sty, rlimit + 8, sright, C_OVERLAY1);
    } else {
        rlimit = g_cw - 14;
    }

    char sleft[256];

    if (sel_len > 0) {
        sfmt(sleft, sizeof sleft, "Ln %d, Col %d  (%d selected)   |   %d lines, %d bytes",
             cur_ln + 1, cur_col + 1, sel_len, g_nlines, g_len);
    } else {
        sfmt(sleft, sizeof sleft, "Ln %d, Col %d   |   %d lines, %d bytes", cur_ln + 1, cur_col + 1,
             g_nlines, g_len);
    }

    if (g_status[0]) {
        scat(sleft, "   |   ", sizeof sleft);
        scat(sleft, g_status, sizeof sleft);
    }

    ui_draw_ellipsis(dc, 14, sty, rlimit - 14, sleft, C_SUBTEXT);
    g_bb_text = CLR_INVALID;
}

/* ----------------------------------------------------------- incremental render */

static void rect_add(RECT *r, int x0, int y0, int x1, int y1)
{
    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    if (r->right <= r->left) {
        r->left = x0;
        r->top = y0;
        r->right = x1;
        r->bottom = y1;
        return;
    }

    if (x0 < r->left) {
        r->left = x0;
    }

    if (y0 < r->top) {
        r->top = y0;
    }

    if (x1 > r->right) {
        r->right = x1;
    }

    if (y1 > r->bottom) {
        r->bottom = y1;
    }
}

static int render(RECT *chg)
{
    chg->left = chg->top = chg->right = chg->bottom = 0;

    if (!bb_ensure()) {
        return 0;
    }

    HDC dc = g_bb_dc;
    build_header_layout(dc);

    if (g_bar_mode) {
        build_bar_layout(dc);
    }

    clamp_scroll();

    int etop = editor_top(), ebot = editor_bottom(), eright = editor_right();
    int vis = visible_lines(), vcols = visible_cols(), cur_ln, cur_col;
    pos_to_lc(g_cur, &cur_ln, &cur_col);
    int sa = 0, sb = 0, sel = has_sel();

    if (sel) {
        sel_range(&sa, &sb);
    }

    int brk1 = -1, brk2 = -1, has_brk = find_matching_bracket(&brk1, &brk2);
    U64 h;

    h = sig_int(sig_int(sig_int(sig_int(SIG_INIT, g_cw), g_ch), etop), g_line_h);

    h = sig_int(sig_int(sig_int(h, g_char_w), g_char_h), g_ui_h) | 1;
    if (h != g_sig_frame || vis > g_sig_row_cap) {
        if (vis > g_sig_row_cap) {
            U64 *ns = (U64 *)xalloc((size_t)(vis + 16) * sizeof(U64));
            if (!ns) {
                return 0;
            }

            xfree(g_sig_row);
            g_sig_row = ns;
            g_sig_row_cap = vis + 16;
        }

        g_sig_frame = h;
        g_sig_toolbar = g_sig_bar = g_sig_rows = g_sig_sb = g_sig_status = 0;
        for (int i = 0; i < g_sig_row_cap; i++) {
            g_sig_row[i] = 0;
        }
        int yt = etop + vis * g_line_h;
        fill_r(dc, 0, yt, GUTTER_W - 1, ebot, C_MANTLE);
        fill_r(dc, GUTTER_W - 1, yt, GUTTER_W, ebot, C_SURFACE0);
        fill_r(dc, GUTTER_W, yt, eright, ebot, C_BASE);
        rect_add(chg, 0, 0, g_cw, g_ch);
    }

    h = sig_int(sig_int(sig_int(sig_int(SIG_INIT, g_cw), g_hover_btn), g_modified), g_syntax);
    h = sig_int(h, g_nbtns);
    for (int i = 0; i < g_nbtns; i++) {
        h = sig_int(sig_int(sig_int(h, g_btns[i].id), g_btns[i].enabled), g_btns[i].active);
    }

    h = sig_bytes(h, g_path, mlen(g_path)) | 1;
    if (h != g_sig_toolbar) {
        g_sig_toolbar = h;
        draw_header(dc);
        rect_add(chg, 0, 0, g_cw, HEADER_H);
    }

    if (g_bar_mode) {
        h = sig_int(sig_int(sig_int(sig_int(SIG_INIT, g_cw), g_bar_mode), g_bar_focus),
                    g_hover_bar);
        h = sig_int(sig_int(sig_int(sig_int(h, g_bar_edit.cur), g_bar_edit.anchor), g_bar_edit.len),
                    g_bar_edit.scroll_x);
        h = sig_int(sig_int(h, g_find_total), g_find_idx);

        h = sig_bytes(sig_int(h, g_nlines), g_bar_buf, g_bar_edit.len) | 1;
        if (h != g_sig_bar) {
            g_sig_bar = h;
            draw_bar(dc);
            rect_add(chg, 0, HEADER_H, g_cw, HEADER_H + BAR_H);
        }
    }

    int find_hl = (g_bar_mode == BAR_FIND && g_bar_edit.len > 0);
    h = sig_int(sig_int(sig_int(sig_int(SIG_INIT, g_scroll_x), g_syntax), vcols), sel);
    h = sig_int(h, find_hl);

    if (find_hl) {
        h = sig_bytes(sig_int(h, g_bar_edit.len), g_bar_buf, g_bar_edit.len);
    }

    h |= 1;

    if (h != g_sig_rows) {
        g_sig_rows = h;
        for (int i = 0; i < vis; i++) {
            g_sig_row[i] = 0;
        }
    }

    int any_row = 0;
    for (int row = 0; row < vis; row++) {
        RowView v;
        row_view(row, cur_ln, cur_col, sel, sa, sb, has_brk, brk1, brk2, vcols, &v);

        h = row_sig(&v, sel) | 1;
        if (h == g_sig_row[row]) {
            continue;
        }

        g_sig_row[row] = h;
        int y = etop + row * g_line_h;
        draw_row(dc, y, eright, vcols, &v, sel, sa, sb);
        rect_add(chg, 0, y, eright, y + g_line_h);
        any_row = 1;
    }

    if (any_row && etop + vis * g_line_h > ebot) {
        g_sig_status = 0;
    }

    h = sig_int(sig_int(sig_int(sig_int(sig_int(SIG_INIT, g_nlines), vis), g_scroll_y), g_sb_drag),
                g_sb_hover) |
        1;
    if (h != g_sig_sb || any_row) {
        g_sig_sb = h;
        draw_scrollbar(dc, etop, ebot, eright, vis);
        rect_add(chg, eright, etop, g_cw, ebot);
    }

    int sel_len = sel ? (sb - sa) : 0;
    h = sig_int(sig_int(sig_int(sig_int(SIG_INIT, cur_ln), cur_col), g_nlines), g_len);

    h = sig_bytes(sig_int(sig_int(h, sel_len), g_cw), g_status, mlen(g_status)) | 1;
    if (h != g_sig_status) {
        g_sig_status = h;
        draw_status(dc, ebot, cur_ln, cur_col, sel_len);
        rect_add(chg, 0, ebot, g_cw, g_ch);
    }

    return 1;
}

static void refresh(void)
{
    RECT chg;

    if (g_hwnd && render(&chg) && chg.right > chg.left) {
        InvalidateRect(g_hwnd, &chg, FALSE);
    }
}

static void on_paint(HWND hw)
{
    PAINTSTRUCT ps;
    refresh();

    HDC dc = BeginPaint(hw, &ps);
    if (dc && g_bb_dc) {
        BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left,
               ps.rcPaint.bottom - ps.rcPaint.top, g_bb_dc, ps.rcPaint.left, ps.rcPaint.top,
               SRCCOPY);
    }

    EndPaint(hw, &ps);
}

/* ----------------------------------------------------------- hit-test & events */

static int pos_from_xy(int x, int y)
{
    int ln = g_scroll_y + (y - editor_top()) / g_line_h;
    if (ln < 0) {
        ln = 0;
    }

    if (ln >= g_nlines) {
        ln = g_nlines - 1;
    }

    int col = g_scroll_x + (x - (GUTTER_W + 8) + g_char_w / 2) / g_char_w;
    return lc_to_pos(ln, col);
}

static void on_button(int id)
{
    g_status[0] = 0;
    switch (id) {
    case ID_NEW: new_doc(); break;
    case ID_OPEN:
        g_bar_mode = BAR_NONE;
        g_bar_focus = 0;
        open_file_dialog();
        break;
    case ID_SAVE:
        if (g_path[0]) {
            save_file(g_path);
        } else {
            save_file_dialog();
        }

        break;
    case ID_SAVEAS: save_file_dialog(); break;
    case ID_UNDO:
        apply_history(g_undo, &g_undo_cnt, g_redo, &g_redo_cnt, "Undid last change");
        ensure_caret_visible();
        update_title();
        refresh();
        break;
    case ID_REDO:
        apply_history(g_redo, &g_redo_cnt, g_undo, &g_undo_cnt, "Redid change");
        ensure_caret_visible();
        update_title();
        refresh();
        break;
    case ID_FIND: start_find_bar(); break;
    case ID_GOTO: start_goto_bar(); break;
    case ID_CUT:
        do_copy(1);
        refresh();
        break;
    case ID_COPY:
        do_copy(0);
        refresh();
        break;
    case ID_PASTE:
        do_paste();
        refresh();
        break;
    case ID_SYNTAX:
        g_syntax = (g_syntax + 1) % SYN_COUNT;
        sfmt(g_status, sizeof g_status, "Syntax: %s", syntax_label(g_syntax));
        refresh();
        break;
    case ID_FIND_PREV: find_step(-1); break;
    case ID_FIND_NEXT: find_step(1); break;
    case ID_GOTO_GO: commit_goto(); break;
    case ID_BAR_CLOSE:
        g_bar_mode = BAR_NONE;
        g_bar_focus = 0;
        g_hover_bar = -1;
        refresh();
        break;
    }
}

static void move_cur(int new_pos, int keep_sel)
{
    if (keep_sel) {
        if (g_sel_anchor < 0) {
            g_sel_anchor = g_cur;
        }
    } else {
        g_sel_anchor = -1;
    }

    g_cur = new_pos;
    ensure_caret_visible();

    if (g_bar_mode == BAR_FIND) {
        update_find_stats();
    }

    refresh();
}

static int g_tracking_leave = 0;

static LRESULT CALLBACK wndproc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        g_cw = LOWORD(lp);
        g_ch = HIWORD(lp);
        clamp_scroll();
        refresh();
        return 0;

    case WM_PAINT: on_paint(hw); return 0;

    case WM_MOUSEMOVE: {
        ui_track_mouse_leave(hw, &g_tracking_leave);
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);

        if (g_sb_drag) {
            int vis = visible_lines(), sbh = editor_bottom() - editor_top(), max_s = g_nlines - vis;

            if (max_s > 0 && sbh > 28) {
                int th = sbh * vis / g_nlines;
                if (th < 28) {
                    th = 28;
                }

                g_scroll_y = g_sb_drag_scroll + (y - g_sb_drag_y) * max_s / (sbh - th);
                clamp_scroll();
                refresh();
            }

            return 0;
        }

        if (g_bar_mode && g_bar_focus && ui_edit_mousemove(&g_bar_edit, hw, g_font_ui, x)) {
            refresh();
            return 0;
        }

        if (g_dragging_sel) {
            g_cur = pos_from_xy(x, y);
            g_want_col = -1;
            ensure_caret_visible();
            refresh();
            return 0;
        }

        int hb = ui_btn_hit(g_btns, g_nbtns, x, y);
        int hbar = g_bar_mode ? ui_btn_hit(g_bar_btns, g_nbar_btns, x, y) : -1;

        int sbh = (x >= editor_right() && y >= editor_top() && y < editor_bottom() &&
                   g_nlines > visible_lines());
        if (hb != g_hover_btn || hbar != g_hover_bar || sbh != g_sb_hover) {
            g_hover_btn = hb;
            g_hover_bar = hbar;
            g_sb_hover = sbh;
            refresh();
        }

        return 0;
    }

    case WM_MOUSELEAVE:
        g_tracking_leave = 0;

        if (g_hover_btn >= 0 || g_hover_bar >= 0 || g_sb_hover) {
            g_hover_btn = g_hover_bar = -1;
            g_sb_hover = 0;
            refresh();
        }

        return 0;

    case WM_LBUTTONDBLCLK: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (y >= editor_top() && y < editor_bottom() && x < editor_right()) {
            g_bar_focus = 0;
            g_dragging_sel = 0;
            select_word_at(pos_from_xy(x, y));
            ensure_caret_visible();
            refresh();
        }

        return 0;
    }

    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);

        int hb = ui_btn_hit(g_btns, g_nbtns, x, y);
        if (hb >= 0) {
            if (g_btns[hb].enabled) {
                on_button(g_btns[hb].id);
            }

            return 0;
        }

        if (g_bar_mode && y >= HEADER_H && y < HEADER_H + BAR_H) {
            int hbar = ui_btn_hit(g_bar_btns, g_nbar_btns, x, y);
            if (hbar >= 0) {
                if (g_bar_btns[hbar].enabled) {
                    on_button(g_bar_btns[hbar].id);
                }

                return 0;
            }

            if (ui_edit_mousedown(&g_bar_edit, hw, g_font_ui, x, y,
                                  (GetKeyState(VK_SHIFT) & 0x8000) != 0)) {
                g_bar_focus = 1;
                refresh();
            }

            return 0;
        }

        if (y >= editor_top() && y < editor_bottom()) {
            if (g_bar_mode == BAR_GOTO) {
                g_bar_mode = BAR_NONE;
                g_bar_focus = 0;
            } else if (g_bar_mode == BAR_FIND) {
                g_bar_focus = 0;
            }

            if (x >= editor_right() && g_nlines > visible_lines()) {
                g_sb_drag = 1;
                g_sb_drag_y = y;
                g_sb_drag_scroll = g_scroll_y;
                SetCapture(hw);
                refresh();
                return 0;
            }

            int p = pos_from_xy(x, y);

            if (GetKeyState(VK_SHIFT) & 0x8000) {
                if (g_sel_anchor < 0) {
                    g_sel_anchor = g_cur;
                }
            } else {
                g_sel_anchor = p;
            }

            g_cur = p;
            g_want_col = -1;
            g_dragging_sel = 1;
            SetCapture(hw);
            refresh();
        }

        return 0;
    }

    case WM_LBUTTONUP:
        if (ui_edit_mouseup(&g_bar_edit)) {
            refresh();
            return 0;
        }

        if (g_sb_drag || g_dragging_sel) {
            g_sb_drag = g_dragging_sel = 0;

            if (g_sel_anchor == g_cur) {
                g_sel_anchor = -1;
            }

            ReleaseCapture();
            refresh();
        }

        return 0;

    case WM_MOUSEWHEEL:
        g_scroll_y -= ((short)HIWORD(wp) / 120) * 3;
        clamp_scroll();
        refresh();
        return 0;

    case WM_CHAR: {
        char c = (char)wp;

        if (GetKeyState(VK_CONTROL) & 0x8000) {
            return 0;
        }

        if (g_bar_mode && g_bar_focus) {
            if (ui_edit_char(&g_bar_edit, wp)) {
                if (g_bar_mode == BAR_FIND) {
                    find_live_update();
                } else {
                    refresh();
                }
            }

            return 0;
        }

        if (c == '\t') {
            return 0;
        }

        if (c >= 32 && c < 127) {
            insert_typed(c);
            refresh();
        }

        return 0;
    }

    case WM_KEYDOWN: {
        int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

        if (g_bar_mode && g_bar_focus) {
            if (ctrl) {
                if (wp == 'F') {
                    start_find_bar();
                    return 0;
                }

                if (wp == 'G') {
                    start_goto_bar();
                    return 0;
                }

                if (wp == 'S') {
                    on_button(shift ? ID_SAVEAS : ID_SAVE);
                    return 0;
                }

                if (wp == 'O') {
                    on_button(ID_OPEN);
                    return 0;
                }

                if (wp == 'N') {
                    on_button(ID_NEW);
                    return 0;
                }
            }

            if (wp == VK_RETURN) {
                if (g_bar_mode == BAR_FIND) {
                    find_step(shift ? -1 : 1);
                } else {
                    commit_goto();
                }

                return 0;
            }

            if (wp == VK_ESCAPE) {
                on_button(ID_BAR_CLOSE);
                return 0;
            }

            {
                int changed = 0;
                if (ui_edit_keydown(&g_bar_edit, hw, wp, &changed)) {
                    if (changed && g_bar_mode == BAR_FIND) {
                        find_live_update();
                    } else {
                        refresh();
                    }
                }
            }
            return 0;
        }

        if (ctrl) {
            if (wp == 'N') {
                on_button(ID_NEW);
                return 0;
            }

            if (wp == 'O') {
                on_button(ID_OPEN);
                return 0;
            }

            if (wp == 'S') {
                on_button(shift ? ID_SAVEAS : ID_SAVE);
                return 0;
            }

            if (wp == 'F') {
                on_button(ID_FIND);
                return 0;
            }

            if (wp == 'G') {
                on_button(ID_GOTO);
                return 0;
            }

            if (wp == 'Z') {
                on_button(shift ? ID_REDO : ID_UNDO);
                return 0;
            }

            if (wp == 'Y') {
                on_button(ID_REDO);
                return 0;
            }

            if (wp == 'X') {
                on_button(ID_CUT);
                return 0;
            }

            if (wp == 'C') {
                on_button(ID_COPY);
                return 0;
            }

            if (wp == 'V') {
                on_button(ID_PASTE);
                return 0;
            }

            if (wp == 'A') {
                g_sel_anchor = 0;
                g_cur = g_len;
                refresh();
                return 0;
            }

            if (wp == VK_HOME) {
                g_want_col = -1;
                move_cur(0, shift);
                return 0;
            }

            if (wp == VK_END) {
                g_want_col = -1;
                move_cur(g_len, shift);
                return 0;
            }

            if (wp == VK_LEFT) {
                g_want_col = -1;
                move_cur(word_left_pos(g_cur), shift);
                return 0;
            }

            if (wp == VK_RIGHT) {
                g_want_col = -1;
                move_cur(word_right_pos(g_cur), shift);
                return 0;
            }

            if (wp == VK_BACK) {
                if (has_sel()) {
                    int a, b;
                    sel_range(&a, &b);
                    delete_range_step(a, b);
                } else if (g_cur > 0) {
                    delete_range_step(word_left_pos(g_cur), g_cur);
                }

                return 0;
            }

            if (wp == VK_DELETE) {
                if (has_sel()) {
                    int a, b;
                    sel_range(&a, &b);
                    delete_range_step(a, b);
                } else if (g_cur < g_len) {
                    delete_range_step(g_cur, word_right_pos(g_cur));
                }

                return 0;
            }

            return 0;
        }

        int ln, col;
        pos_to_lc(g_cur, &ln, &col);
        switch (wp) {
        case VK_TAB:
            if (shift) {
                unindent_lines();
            } else {
                insert_bytes("    ", 4);
            }

            refresh();
            return 0;
        case VK_LEFT:
            g_want_col = -1;

            if (!shift && has_sel()) {
                int a, b;
                sel_range(&a, &b);
                move_cur(a, 0);
            } else if (g_cur > 0) {
                move_cur(g_cur - 1, shift);
            }

            return 0;
        case VK_RIGHT:
            g_want_col = -1;

            if (!shift && has_sel()) {
                int a, b;
                sel_range(&a, &b);
                move_cur(b, 0);
            } else if (g_cur < g_len) {
                move_cur(g_cur + 1, shift);
            }

            return 0;
        case VK_UP:
            if (g_want_col < 0) {
                g_want_col = col;
            }

            if (ln > 0) {
                move_cur(lc_to_pos(ln - 1, g_want_col), shift);
            }

            return 0;
        case VK_DOWN:
            if (g_want_col < 0) {
                g_want_col = col;
            }

            if (ln + 1 < g_nlines) {
                move_cur(lc_to_pos(ln + 1, g_want_col), shift);
            }

            return 0;
        case VK_PRIOR:
            if (g_want_col < 0) {
                g_want_col = col;
            }

            move_cur(lc_to_pos(ln - visible_lines(), g_want_col), shift);
            return 0;
        case VK_NEXT:
            if (g_want_col < 0) {
                g_want_col = col;
            }

            move_cur(lc_to_pos(ln + visible_lines(), g_want_col), shift);
            return 0;
        case VK_HOME:
            g_want_col = -1;
            move_cur(g_lines[ln], shift);
            return 0;
        case VK_END:
            g_want_col = -1;
            move_cur(line_end(ln), shift);
            return 0;
        case VK_RETURN:
            insert_newline();
            refresh();
            return 0;
        case VK_BACK:
            if (has_sel()) {
                int a, b;
                sel_range(&a, &b);
                delete_range_step(a, b);
            } else if (g_cur > 0) {
                delete_range_step(g_cur - 1, g_cur);
            }

            return 0;
        case VK_DELETE:
            if (has_sel()) {
                int a, b;
                sel_range(&a, &b);
                delete_range_step(a, b);
            } else if (g_cur < g_len) {
                delete_range_step(g_cur, g_cur + 1);
            }

            return 0;
        case VK_ESCAPE:
            if (g_bar_mode) {
                on_button(ID_BAR_CLOSE);
            } else if (has_sel()) {
                g_sel_anchor = -1;
                refresh();
            }

            return 0;
        case VK_F3:
            if (g_bar_mode == BAR_FIND && g_bar_edit.len > 0) {
                find_step(shift ? -1 : 1);
            }

            return 0;
        }
        return 0;
    }

    case WM_CLOSE:
        if (!confirm_discard()) {
            return 0;
        }

        DestroyWindow(hw);
        return 0;

    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hw, msg, wp, lp);
}

void entry(void)
{
    WNDCLASSEXA wc;
    RECT wr = {0, 0, g_cw, g_ch}, cr;
    MSG msg;

    ensure_cap(4096);

    if (!g_text) {
        ExitProcess(1);
    }

    rebuild_lines();

    if (!g_lines) {
        ExitProcess(1);
    }

    g_font_ui = CreateFontA(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, VARIABLE_PITCH | FF_SWISS,
                            "Segoe UI");
    g_font_ui_bold = CreateFontA(-14, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0,
                                 VARIABLE_PITCH | FF_SWISS, "Segoe UI");
    g_font_mono = CreateFontA(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, FIXED_PITCH | FF_MODERN,
                              "Consolas");

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "PetraEdit";
    RegisterClassExA(&wc);

    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    g_hwnd = CreateWindowExA(0, "PetraEdit", "Edit - Untitled", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top,
                             NULL, NULL, wc.hInstance, NULL);
    if (!g_hwnd) {
        ExitProcess(1);
    }

    if (GetClientRect(g_hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
        g_cw = cr.right;
        g_ch = cr.bottom;
    }

    ui_measure_font(g_hwnd, g_font_ui, &g_ui_w, &g_ui_h);
    ui_measure_font(g_hwnd, g_font_mono, &g_char_w, &g_char_h);
    g_line_h = g_char_h + LINE_PAD;

    const char *cl = GetCommandLineA();
    char prog[260], arg[260];
    next_arg(&cl, prog, sizeof prog);

    if (next_arg(&cl, arg, sizeof arg) && arg[0]) {
        char full[300];
        GetFullPathNameA(arg, sizeof full, full, NULL);
        load_file(full);
    } else {
        update_title();
    }

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    clear_undo_redo();
    bb_free();
    xfree(g_sig_row);
    xfree(g_clip);
    xfree(g_lines);
    xfree(g_text);
    DeleteObject(g_font_ui);
    DeleteObject(g_font_ui_bold);
    DeleteObject(g_font_mono);
    ExitProcess(0);
}

/* chat_tools.inl -- What Petra can do on this PC: the tools, what they need permission for, and
 * how they run. Part of chat.c.
 *
 * The model asks for a tool with <tool_call>{"name":..., "arguments":{...}}</tool_call> (the form
 * that Qwen models are trained on; cloud models are told it in the instructions). chat.c asks the
 * user, runs the tool on a thread, and sends the result back in <tool_response>. Windows are read
 * and driven through PetraUiTreeQuery and PetraUiSendInput: no pictures, and the mouse of the user
 * stays where it is. The kernel gives that right to this program only, and lets no program send
 * input to it, so that nothing but the user can press Allow.
 */

/* PetraUiSendInput opcodes (kernel ABI; numeric values must not change). */
enum UiInputKind {
    UI_IN_CLICK = 4,
    UI_IN_RCLICK = 5,
    UI_IN_KEYDOWN = 6,
    UI_IN_KEYUP = 7,
    UI_IN_CHAR = 8,
    UI_IN_RAW_KEYDOWN = 10,
    UI_IN_RAW_KEYUP = 11,
    UI_IN_CLOSE = 12,
    UI_IN_DBLCLICK = 13
};

/* PetraUiTree item kinds (character tags; values must not change). */
enum UiItemKind {
    UI_ITEM_BUTTON = 'b',
    UI_ITEM_EDIT = 'e',
    UI_ITEM_LIST = 'l',
    UI_ITEM_TEXT = 't'
};

/* Sentinel return values from run_capture() (non-negative = process exit code). */
enum { RUN_FAILED = -1, RUN_STILL_RUNNING = -2 };

typedef unsigned __int64(WINAPI *UiTreeFn)(unsigned flags, char *buf, unsigned cap);
typedef unsigned __int64(WINAPI *UiInputFn)(unsigned __int64 hwnd, unsigned kind, __int64 a,
                                            __int64 b);
typedef unsigned __int64(WINAPI *DiagFn)(unsigned index, char *buf, unsigned cap);
typedef unsigned __int64(WINAPI *SelfPrivFn)(unsigned *blocked, char *reason, unsigned cap);
typedef unsigned __int64(WINAPI *PipePrivFn)(HANDLE pipe, char *reason, unsigned cap);

typedef struct Call {
    int tool; /* index, or -1: unknown */
    char name[40];
    char *args; /* the JSON object */
} Call;

typedef struct UiItem {
    int num, x, y, x0, y0;
    unsigned __int64 ctrl;
    char kind;
    char text[120];
} UiItem;

static UiTreeFn g_ui_tree;
static UiInputFn g_ui_input;
static DiagFn g_diag;
static SelfPrivFn g_self_priv;
static PipePrivFn g_pipe_priv;
static int g_run_priv; /* the conversation has protected content: it stays on this PC */
static struct {
    unsigned __int64 hwnd;
    int pid;
    char title[80];
} g_win[64]; /* number = index + 1 */
static int g_nwin;
static UiItem g_item[200]; /* of the last look */
static int g_nitem;
static unsigned __int64 g_item_hwnd;
static volatile LONG g_tool_stop; /* the user pressed Stop */

/* ----------------------------------------------------------- JSON */

static const char *js_ws(const char *p)
{
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
        p++;
    }
    return p;
}

/* The end of the value at p. */
static const char *js_skip(const char *p)
{
    int depth = 0;
    p = js_ws(p);
    do {
        if (*p == '"') {
            for (p++; *p && *p != '"'; p++) {
                if (*p == '\\' && p[1]) {
                    p++;
                }
            }

            if (*p) {
                p++;
            }
        } else if (*p == '{' || *p == '[') {
            depth++;
            p++;
        } else if (*p == '}' || *p == ']') {
            depth--;
            p++;
        } else if (*p) {
            p++;

            if (!depth) {
                while (*p && *p != ',' && *p != '}' && *p != ']') {
                    p++;
                }
            }
        }
    } while (*p && depth > 0);
    return p;
}

/* The value of key in the object at p, or NULL. */
static const char *js_get(const char *p, const char *key)
{
    size_t kl = strlen(key);

    p = js_ws(p);
    if (*p != '{') {
        return NULL;
    }

    for (p = js_ws(p + 1); *p == '"';) {
        const char *k = p + 1;
        const char *e = js_skip(p);

        const char *v = js_ws(e);
        if (*v != ':') {
            return NULL;
        }

        v = js_ws(v + 1);

        if ((size_t)(e - k - 1) == kl && !strncmp(k, key, kl)) {
            return v;
        }

        p = js_ws(js_skip(v));
        if (*p != ',') {
            return NULL;
        }

        p = js_ws(p + 1);
    }
    return NULL;
}

/* The elements of an array: for (e = js_first(a); e; e = js_next(e)) */
static const char *js_first(const char *a)
{
    if (!a) {
        return NULL;
    }

    a = js_ws(a);
    if (*a != '[') {
        return NULL;
    }

    a = js_ws(a + 1);
    return (*a && *a != ']') ? a : NULL;
}

static const char *js_next(const char *e)
{
    e = js_ws(js_skip(e));
    return (*e == ',') ? js_ws(e + 1) : NULL;
}

static int utf8_put(unsigned cp, char *o)
{
    if (cp < 0x80u) {
        o[0] = (char)cp;
        return 1;
    }

    if (cp < 0x800u) {
        o[0] = (char)(0xC0u | (cp >> 6));
        o[1] = (char)(0x80u | (cp & 63u));
        return 2;
    }

    if (cp < 0x10000u) {
        o[0] = (char)(0xE0u | (cp >> 12));
        o[1] = (char)(0x80u | ((cp >> 6) & 63u));
        o[2] = (char)(0x80u | (cp & 63u));
        return 3;
    }

    o[0] = (char)(0xF0u | (cp >> 18));
    o[1] = (char)(0x80u | ((cp >> 12) & 63u));
    o[2] = (char)(0x80u | ((cp >> 6) & 63u));
    o[3] = (char)(0x80u | (cp & 63u));
    return 4;
}

/* Decodes \uXXXX (and an optional UTF-16 surrogate pair) starting at *vp == 'u'.
 * Advances *vp to the last consumed hex digit so the caller's loop advances past it. */
static unsigned parse_unicode_escape(const char **vp, const char *end)
{
    const char *v = *vp;
    char hi[5];
    unsigned cp;

    hi[0] = v[1];
    hi[1] = v[2];
    hi[2] = v[3];
    hi[3] = v[4];
    hi[4] = 0;
    cp = (unsigned)strtoul(hi, NULL, 16);
    v += 4;

    if (cp >= HIGH_SURROGATE_START && cp < LOW_SURROGATE_START && (end - v) > 7 && v[1] == '\\' &&
        v[2] == 'u') {
        char lo[5];
        lo[0] = v[3];
        lo[1] = v[4];
        lo[2] = v[5];
        lo[3] = v[6];
        lo[4] = 0;
        cp = 0x10000u + ((cp - HIGH_SURROGATE_START) << 10) +
             ((unsigned)strtoul(lo, NULL, 16) - LOW_SURROGATE_START);
        v += 6;
    }

    *vp = v;
    return cp;
}

/* A string value unescaped, or any other value as it stands. Returns a copy to free(). */
static char *js_dup(const char *v)
{
    const char *e;
    char *out;
    size_t o = 0;

    if (!v) {
        return NULL;
    }

    e = js_skip(v);

    out = (char *)malloc((size_t)(e - v) + 8);
    if (!out) {
        return NULL;
    }

    if (*v != '"') {
        while (e > v && (e[-1] == ' ' || e[-1] == '\n' || e[-1] == '\r')) {
            e--;
        }
        memcpy(out, v, (size_t)(e - v));
        out[e - v] = 0;
        return out;
    }

    for (v++; v < e && *v != '"'; v++) {
        if (*v != '\\') {
            out[o++] = *v;
            continue;
        }

        v++;

        if (*v == 'n') {
            out[o++] = '\n';
        } else if (*v == 't') {
            out[o++] = '\t';
        } else if (*v == 'r') {
            /* drop carriage return */
        } else if (*v == 'u' && (e - v) > 5) {
            unsigned cp = parse_unicode_escape(&v, e);
            o += (size_t)utf8_put(cp, out + o);
        } else {
            out[o++] = *v;
        }
    }
    out[o] = 0;
    return out;
}

static void js_text(const char *v, char *out, int cap)
{
    char *s = js_dup(v);
    int n;
    scpy(out, s ? s : "", cap);
    n = mlen(out); /* no half character at the end */
    while (n > 0 && s && s[n] && is_utf8_cont((unsigned char)s[n])) {
        out[--n] = 0;
    }
    free(s);
}

static int js_int(const char *v, int def)
{
    if (!v) {
        return def;
    }

    if (*v == '"') {
        v++;
    }

    return ((*v >= '0' && *v <= '9') || *v == '-') ? (int)strtol(v, NULL, 10) : def;
}

static unsigned __int64 js_hex(const char *v)
{
    return (v && *v == '"') ? _strtoui64(v + 1, NULL, 0) : 0;
}

/* ----------------------------------------------------------- results */

/* max: what the context of the model allows; bad: it did not work; priv: protected content is in it
 */
typedef struct Out {
    char *s;
    int n, cap, max, bad, priv;
} Out;

static void say_n(Out *o, const char *s, int n)
{
    if (o->n + n > o->max) {
        n = o->max - o->n;
    }

    if (n <= 0) {
        return;
    }

    if (o->n + n + 1 > o->cap) {
        int cap = (o->n + n + 1) * 2 + 1024;

        char *t = (char *)realloc(o->s, (size_t)cap);
        if (!t) {
            return;
        }

        o->s = t;
        o->cap = cap;
    }

    memcpy(o->s + o->n, s, (size_t)n);
    o->n += n;
    o->s[o->n] = 0;
}

static void say_v(Out *o, const char *fmt, va_list ap)
{
    char b[2048];
    vsnprintf(b, sizeof b, fmt, ap);
    say_n(o, b, (int)strlen(b));
}

static void say(Out *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    say_v(o, fmt, ap);
    va_end(ap);
}

static void out_error(Out *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    say_v(o, fmt, ap);
    va_end(ap);
    o->bad = 1;
}

/* ----------------------------------------------------------- windows */

static void tools_init(void)
{
    HMODULE u = GetModuleHandleA("user32.dll");
    HMODULE k = GetModuleHandleA("kernel32.dll");
    g_ui_tree = (UiTreeFn)(void *)GetProcAddress(u, "PetraUiTreeQuery");
    g_ui_input = (UiInputFn)(void *)GetProcAddress(u, "PetraUiSendInput");
    g_diag = (DiagFn)(void *)GetProcAddress(k, "PetraDiagQuery");
    g_self_priv = (SelfPrivFn)(void *)GetProcAddress(k, "PetraPrivacyQuery");
    g_pipe_priv = (PipePrivFn)(void *)GetProcAddress(k, "PetraPipePeerPrivacy");
}

#define TREE_CAP 262144
static char *ui_tree(void)
{
    char *b = g_ui_tree ? (char *)malloc(TREE_CAP) : NULL;
    if (b && !g_ui_tree(1, b, TREE_CAP)) {
        free(b);
        b = NULL;
    }

    return b;
}

static int win_number(unsigned __int64 h, int pid, const char *title)
{
    int i;
    for (i = 0; i < g_nwin && (g_win[i].hwnd != h || g_win[i].pid != pid); i++) {
    } /* handles are used again */

    if (i == 64) {
        return 0;
    }

    if (i == g_nwin) {
        g_nwin++;
    }

    g_win[i].hwnd = h;
    g_win[i].pid = pid;
    scpy(g_win[i].title, title, sizeof g_win[i].title);
    return i + 1;
}

/* Lists the windows of other programs; returns how many. o can be NULL: only numbers them. */
static int list_windows(const char *tree, Out *o)
{
    int n = 0;
    const char *w;

    if (g_nwin == 64) {
        g_nwin = 0; /* full of closed windows: number them again */
    }

    for (w = js_first(js_get(tree, "windows")); w; w = js_next(w)) {
        char title[80];
        int num;
        const char *f = js_get(w, "focused");

        if (js_int(js_get(w, "pid"), 0) == (int)GetCurrentProcessId()) {
            continue;
        }

        js_text(js_get(w, "title"), title, sizeof title);

        if (!title[0] ||
            !(num = win_number(js_hex(js_get(w, "hwnd")), js_int(js_get(w, "pid"), 0), title))) {
            continue;
        }

        n++;

        /* The title can be part of the content; reading the window marks the conversation. */
        if (o && js_get(w, "private") && !g_run_priv) {
            say(o, "%d: (a window with protected content)\n", num);
        } else if (o) {
            say(o, "%d: \"%s\"%s\n", num, title, (f && *f == 't') ? " (in front)" : "");
        }
    }
    for (w = js_first(js_get(tree, "terminals")); w; w = js_next(w)) {
        char title[80];
        js_text(js_get(w, "title"), title, sizeof title);

        if (o) {
            say(o, "T%d: \"%s\" (can be read only)\n", js_int(js_get(w, "id"), 0), title);
        }
    }
    return n;
}

/* The window that the arguments mean: its number, or a part of its title. */
static int find_window(const char *tree, const char *args, Out *o)
{
    char s[80];
    int num, i;
    list_windows(tree, NULL);
    js_text(js_get(args, "window"), s, sizeof s);

    num = atoi(s);
    if (num < 1 || num > g_nwin) {
        num = 0;
        for (i = 0; i < g_nwin && s[0]; i++) {
            if (ui_has(g_win[i].title, s)) {
                num = i + 1;
            }
        }
    }

    if (num) {
        const char *w;
        for (w = js_first(js_get(tree, "windows")); w; w = js_next(w)) {
            if (js_hex(js_get(w, "hwnd")) == g_win[num - 1].hwnd) {
                return num;
            }
        }
    }

    out_error(o, "There is no such window. Open windows:\n");

    if (!list_windows(tree, o)) {
        say(o, "(none)\n");
    }

    return 0;
}

static int item_before(const UiItem *a, const UiItem *b)
{
    int dy = a->y - b->y;
    return dy < -7 || (dy <= 7 && a->x < b->x);
}

static void item_add(int x0, int y0, int x1, int y1, unsigned __int64 ctrl, char kind,
                     const char *text)
{
    UiItem it, *p;
    int i;

    if (g_nitem == 200) {
        return;
    }

    memset(&it, 0, sizeof it);
    it.x0 = x0;
    it.y0 = y0;
    it.x = (x0 + x1) / 2;
    it.y = (y0 + y1) / 2;
    it.ctrl = ctrl;
    it.kind = kind;
    scpy(it.text, text, sizeof it.text);
    for (p = g_item, i = g_nitem++; i > 0 && item_before(&it, &p[i - 1]); i--) {
        p[i] = p[i - 1];
    }
    p[i] = it;
}

static void parse_screen_rect(const char *arr, int ox, int oy, int *x0, int *y0, int *x1, int *y1)
{
    const char *r = js_first(arr);
    *x0 = js_int(r, 0) - ox;
    r = js_next(r);
    *y0 = js_int(r, 0) - oy;
    r = js_next(r);
    *x1 = js_int(r, 0) - ox;
    r = js_next(r);
    *y1 = js_int(r, 0) - oy;
}

static const char *kind_prefix(char kind)
{
    if (kind == UI_ITEM_BUTTON) {
        return "button ";
    }

    if (kind == UI_ITEM_EDIT) {
        return "box ";
    }

    if (kind == UI_ITEM_LIST) {
        return "list ";
    }

    return "";
}

static char control_item_kind(char type_initial)
{
    if (type_initial == 'B') {
        return UI_ITEM_BUTTON;
    }

    if (type_initial == 'E') {
        return UI_ITEM_EDIT;
    }

    if (type_initial == 'L') {
        return UI_ITEM_LIST;
    }

    return UI_ITEM_TEXT;
}

/* What a window shows, line by line, with a number for each item that can be clicked. */
static void read_window(const char *tree, int num, Out *o)
{
    const char *w, *e;
    int ox, oy, x1, y1, cw, ch, i;
    for (w = js_first(js_get(tree, "windows")); w; w = js_next(w)) {
        if (js_hex(js_get(w, "hwnd")) == g_win[num - 1].hwnd) {
            break;
        }
    }

    if (!w) {
        out_error(o, "The window is closed now.\n");
        return;
    }

    if (js_get(w, "private")) {
        o->priv = 1;
    }

    parse_screen_rect(js_get(w, "client"), 0, 0, &ox, &oy, &x1, &y1);
    cw = x1 - ox;
    ch = y1 - oy;
    g_nitem = 0;
    g_item_hwnd = g_win[num - 1].hwnd;

    for (e = js_first(js_get(w, "controls")); e; e = js_next(e)) {
        char t[120], ty[16];
        int rx0, ry0, rx1, ry1;
        parse_screen_rect(js_get(e, "screen"), ox, oy, &rx0, &ry0, &rx1, &ry1);
        js_text(js_get(e, "text"), t, sizeof t);
        js_text(js_get(e, "type"), ty, sizeof ty);

        if (ty[0] == 'S' && !t[0]) {
            continue; /* a label without text, a scroll bar */
        }

        item_add(rx0, ry0, rx1, ry1, js_hex(js_get(e, "hwnd")), control_item_kind(ty[0]), t);
    }

    for (e = js_first(js_get(w, "texts")); e; e = js_next(e)) {
        char t[120];
        int rx0, ry0, rx1, ry1;
        parse_screen_rect(js_get(e, "screen"), ox, oy, &rx0, &ry0, &rx1, &ry1);
        js_text(js_get(e, "text"), t, sizeof t);
        item_add(rx0, ry0, rx1, ry1, 0, UI_ITEM_TEXT, t);
    }

    say(o, "Window %d \"%s\", %d x %d\n", num, g_win[num - 1].title, cw, ch);

    if (!g_nitem) {
        say(o, "It shows no text that can be read (it may draw with the graphics card). Click with "
               "x and y.\n");
        return;
    }

    for (i = 0; i < g_nitem; i++) {
        UiItem *p = &g_item[i];
        int same_row = i && (p->y - g_item[i - 1].y <= 7);
        const char *sep = !i ? "" : (same_row ? " | " : "\n");
        const char *label = (p->kind == UI_ITEM_EDIT && !p->text[0]) ? "(empty)" : p->text;
        p->num = i + 1;
        say(o, "%s[%d] %s%s", sep, p->num, kind_prefix(p->kind), label);
    }
    say(o, "\n");
}

/* The last lines of terminal T<id>; 0 = the arguments do not name a terminal. */
static int read_terminal(const char *tree, const char *args, Out *o)
{
    char s[16], *t;
    const char *w;
    js_text(js_get(args, "window"), s, sizeof s);

    if (s[0] != 'T' || s[1] < '0' || s[1] > '9') {
        return 0;
    }

    for (w = js_first(js_get(tree, "terminals")); w; w = js_next(w)) {
        if (js_int(js_get(w, "id"), -1) != atoi(s + 1)) {
            continue;
        }

        o->priv = 1; /* nobody knows what was listed there, W: perhaps */

        if ((t = js_dup(js_get(w, "text"))) != NULL) {
            say_n(o, t, (int)strlen(t));
        }

        free(t);
        return 1;
    }
    out_error(o, "There is no terminal %s.\n", s);
    return 1;
}

/* After an action: what the window shows now. */
static void look_again(int num, Out *o)
{
    int before = g_nwin;
    char *tree;
    const char *w;
    Sleep(400);

    if (!(tree = ui_tree())) {
        return;
    }

    list_windows(tree, NULL);

    if (g_nwin > before) { /* a question or another window came up: that is where it goes on */
        num = g_nwin;
        say(o, "This opened window %d:\n", num);
    } else {
        say(o, "Now:\n");
    }

    for (w = js_first(js_get(tree, "windows"));
         w && js_hex(js_get(w, "hwnd")) != g_win[num - 1].hwnd; w = js_next(w)) {
    }

    if (w) {
        read_window(tree, num, o);
    } else {
        say(o, "The window has closed. Open windows:\n");

        if (!list_windows(tree, o)) {
            say(o, "(none)\n");
        }
    }

    free(tree);
}

static int send_key(unsigned __int64 h, int vk, int ch)
{
    return g_ui_input(h, UI_IN_KEYDOWN, vk, ch) && g_ui_input(h, UI_IN_KEYUP, vk, 0);
}

static int click_at(int num, int item, int x, int y, int kind, Out *o)
{
    unsigned __int64 h = g_win[num - 1].hwnd;
    int i;

    if (item > 0) {
        for (i = 0; i < g_nitem && g_item[i].num != item; i++) {
        }

        if (i == g_nitem || g_item_hwnd != h) {
            out_error(o, "There is no item %d. Use read_window first.\n", item);
            return 0;
        }

        if (g_item[i].ctrl) {
            h = g_item[i].ctrl;
            x = g_item[i].x - g_item[i].x0;
            y = g_item[i].y - g_item[i].y0;
        } else {
            x = g_item[i].x;
            y = g_item[i].y;
        }
    } else if (x < 0 || y < 0) {
        out_error(o, "Say what to click: \"item\", or \"x\" and \"y\".\n");
        return 0;
    }

    if (!g_ui_input(h, (unsigned)kind, x, y)) {
        out_error(o, GetLastError() == ERROR_ACCESS_DENIED
                         ? "PetraOS protects this window: only the user can use it.\n"
                         : "The click did not reach the window.\n");
        return 0;
    }

    return 1;
}

static unsigned utf8_decode_next(const char **sp)
{
    const char *s = *sp;
    unsigned char c = (unsigned char)*s++;
    unsigned cp = c;

    int more = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : 0;
    if (more) {
        cp = c & (0x3Fu >> more);
        while (more-- && is_utf8_cont((unsigned char)*s)) {
            cp = (cp << 6) | ((unsigned char)*s++ & 0x3Fu);
        }
    }

    *sp = s;
    return cp;
}

static int type_text(unsigned __int64 h, const char *s)
{
    int n = 0;
    while (*s && !g_tool_stop) {
        unsigned cp = utf8_decode_next(&s);
        if (cp == '\n') {
            if (!send_key(h, VK_RETURN, '\r')) {
                return 0;
            }
        } else if (cp == '\t') {
            if (!send_key(h, VK_TAB, '\t')) {
                return 0;
            }
        } else if (!g_ui_input(h, UI_IN_CHAR, cp, 0)) {
            return 0;
        }

        if (++n % 32 == 0) {
            Sleep(15); /* the queue of the window is finite */
        }
    }
    return 1;
}

static int press_key(unsigned __int64 h, const char *k, Out *o)
{
    static const struct {
        const char *name;
        int vk, ch;
    } keys[] = {{"enter", VK_RETURN, '\r'}, {"return", VK_RETURN, '\r'},
                {"tab", VK_TAB, '\t'},      {"esc", VK_ESCAPE, 27},
                {"escape", VK_ESCAPE, 27},  {"backspace", VK_BACK, 8},
                {"delete", VK_DELETE, 0},   {"del", VK_DELETE, 0},
                {"insert", VK_INSERT, 0},   {"space", VK_SPACE, ' '},
                {"up", VK_UP, 0},           {"down", VK_DOWN, 0},
                {"left", VK_LEFT, 0},       {"right", VK_RIGHT, 0},
                {"home", VK_HOME, 0},       {"end", VK_END, 0},
                {"pageup", VK_PRIOR, 0},    {"pagedown", VK_NEXT, 0}};
    int ctrl = 0, shift = 0, vk = 0, ch = 0, i, ok;
    for (;;) {
        if (!_strnicmp(k, "ctrl+", 5)) {
            ctrl = 1;
            k += 5;
        } else if (!_strnicmp(k, "shift+", 6)) {
            shift = 1;
            k += 6;
        } else {
            break;
        }
    }
    for (i = 0; i < (int)(sizeof keys / sizeof *keys); i++) {
        if (!_stricmp(k, keys[i].name)) {
            vk = keys[i].vk;
            ch = keys[i].ch;
        }
    }

    if (!vk && (k[0] == 'f' || k[0] == 'F') && atoi(k + 1) >= 1 && atoi(k + 1) <= 12) {
        vk = VK_F1 + atoi(k + 1) - 1;
    }

    if (!vk && k[0] && !k[1]) {
        vk = ch_up(k[0]);
        ch = shift ? ch_up(k[0]) : k[0];
    }

    if (!vk) {
        out_error(o, "There is no key \"%s\".\n", k);
        return 0;
    }

    if (!ctrl && !shift) {
        return send_key(h, vk, ch);
    }

    /* The target asks GetKeyState for Ctrl and Shift: these presses change it. */
    if (ctrl) {
        g_ui_input(h, UI_IN_RAW_KEYDOWN, VK_CONTROL, 0);
    }

    if (shift) {
        g_ui_input(h, UI_IN_RAW_KEYDOWN, VK_SHIFT, 0);
    }

    ok = g_ui_input(h, UI_IN_RAW_KEYDOWN, vk, ctrl ? 0 : ch) &&
         g_ui_input(h, UI_IN_RAW_KEYUP, vk, 0);

    if (shift) {
        g_ui_input(h, UI_IN_RAW_KEYUP, VK_SHIFT, 0);
    }

    if (ctrl) {
        g_ui_input(h, UI_IN_RAW_KEYUP, VK_CONTROL, 0);
    }

    return ok;
}

/* ----------------------------------------------------------- programs and commands */

static int start_program(const char *cmd, const char *dir)
{
    char b[1200];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    scpy(b, cmd, sizeof b);

    if (!CreateProcessA(NULL, b, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        return 0;
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

/* Finds a program by its name in the menu, by its file name, or by its path. */
static int find_app(const char *name, char *cmd, int cap, Out *o)
{
    char path[320], line[512], list[600] = "";
    WIN32_FIND_DATAA fd;
    FILE *f;
    HANDLE h;

    if (strchr(name, '\\') || strchr(name, ':')) {
        if (GetFileAttributesA(name) == INVALID_FILE_ATTRIBUTES) {
            out_error(o, "There is no file %s.\n", name);
            return 0;
        }

        snprintf(cmd, (size_t)cap, "\"%s\"", name);
        return 1;
    }

    f = fopen("C:\\Home\\.petra\\apps.cfg", "rb");
    while (f && fgets(line, sizeof line, f)) { /* enabled|Label|Path|Args */
        char *label, *p, *a;
        line[strcspn(line, "\r\n")] = 0;

        if (line[0] == '#' || !(label = strchr(line, '|'))) {
            continue;
        }

        *label++ = 0;

        if (!(p = strchr(label, '|'))) {
            continue;
        }

        *p++ = 0;

        a = strchr(p, '|');
        if (a) {
            *a++ = 0;
        }

        if (!_strnicmp(p, "builtin:", 8)) {
            continue;
        }

        if (!_stricmp(label, name)) {
            fclose(f);
            snprintf(cmd, (size_t)cap,
                     strchr(p, '\\') ? "\"%s\" %s" : "\"C:\\PetraOS\\system\\%s\" %s", p,
                     a ? a : "");
            return 1;
        }

        if (strlen(list) + strlen(label) + 4 < sizeof list) {
            strcat(list, label);
            strcat(list, ", ");
        }
    }

    if (f) {
        fclose(f);
    }

    snprintf(path, sizeof path, "C:\\PetraOS\\system\\%s%s", name,
             ui_has(name, ".exe") ? "" : ".exe");

    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        snprintf(cmd, (size_t)cap, "\"%s\"", path);
        return 1;
    }

    if (!list[0] &&
        (h = FindFirstFileA("C:\\PetraOS\\system\\*.exe", &fd)) != INVALID_HANDLE_VALUE) {
        do {
            if (strlen(list) + strlen(fd.cFileName) + 4 < sizeof list) {
                strcat(list, fd.cFileName);
                strcat(list, ", ");
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }

    out_error(o, "There is no program \"%s\". Programs: %s\n", name, list);
    return 0;
}

/* Ends a process and what it started. */
static void kill_tree(DWORD pid, int depth)
{
    PROCESSENTRY32 pe;
    DWORD child[32];
    int n = 0;
    HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);

    if (p) {
        TerminateProcess(p, 1);
        CloseHandle(p);
    }

    if (s == INVALID_HANDLE_VALUE) {
        return;
    }

    memset(&pe, 0, sizeof pe);
    pe.dwSize = sizeof pe;

    if (Process32First(s, &pe)) {
        do {
            if (pe.th32ParentProcessID == pid && n < 32) {
                child[n++] = pe.th32ProcessID;
            }
        } while (Process32Next(s, &pe));
    }

    CloseHandle(s);
    while (n > 0 && depth < 8) {
        kill_tree(child[--n], depth + 1);
    }
}

/* Runs a command line without a window and collects what it prints.
 * until: come back as soon as it printed this, and let it run on.
 * Returns the exit code, RUN_FAILED for a failure, RUN_STILL_RUNNING while it still runs. */
static int run_capture(const char *cmdline, const char *until, int seconds, Out *o)
{
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE r = NULL, w = NULL;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char *cmd = _strdup(cmdline);
    char buf[2048];
    DWORD t0 = GetTickCount(), got, avail, code = 1;
    int ok;

    if (!cmd || !CreatePipe(&r, &w, &sa, 0)) {
        free(cmd);
        return RUN_FAILED;
    }

    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = w;
    ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, "C:\\", &si, &pi);
    CloseHandle(w);
    free(cmd);

    if (!ok) {
        CloseHandle(r);
        return RUN_FAILED;
    }

    for (;;) {
        int ended = WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0;
        while (PeekNamedPipe(r, NULL, 0, NULL, &avail, NULL) && avail) {
            if (!ReadFile(r, buf, avail < sizeof buf ? avail : sizeof buf, &got, NULL) || !got) {
                break;
            }

            say_n(o, buf, (int)got);
        }

        if (ended) {
            GetExitCodeProcess(pi.hProcess, &code);
            ok = (int)code;
            break;
        }

        if (until && o->s && strstr(o->s, until)) {
            ok = RUN_STILL_RUNNING;
            break;
        }

        if (g_tool_stop || GetTickCount() - t0 > (DWORD)seconds * 1000) {
            kill_tree(pi.dwProcessId, 0);

            if (g_tool_stop) {
                out_error(o, "\n(stopped by the user)\n");
            } else {
                out_error(o, "\n(stopped after %d seconds)\n", seconds);
            }

            ok = RUN_FAILED;
            break;
        }

        Sleep(30);
    }

    if (!g_pipe_priv || g_pipe_priv(r, NULL, 0) != 0) {
        o->priv = 1;
    }

    CloseHandle(r);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return ok;
}

/* ----------------------------------------------------------- files */

/* This program may read ai.cfg, which holds the API key and the permissions below. The assistant
 * must not: neither that file nor the ones of the system. */
static int path_ok(const char *path, int write, char *full, int cap, Out *o)
{
    char up[520];
    int i;

    if (!path || !path[0] || (path[0] == '\\' && path[1] == '\\') ||
        !GetFullPathNameA(path, (DWORD)cap, full, NULL)) {
        out_error(o, "This is not a path like C:\\Home\\a.txt.\n");
        return 0;
    }

    for (i = 0; full[i] && i + 1 < (int)sizeof up; i++) {
        up[i] = (full[i] == '/') ? '\\' : ch_up(full[i]);
    }
    up[i] = 0;

    if (strstr(up, "AI.CFG") || strstr(up, "DEV.KEY") || (write && strstr(up, ":\\PETRAOS"))) {
        out_error(o, "PetraOS does not let the assistant use this file.\n");
        return 0;
    }

    return 1;
}

static void tool_list_files(const char *full, Out *o)
{
    char pat[540];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int n = 0;
    snprintf(pat, sizeof pat, "%s%s*", full, full[strlen(full) - 1] == '\\' ? "" : "\\");

    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        out_error(o, "There is no folder %s, or it is empty.\n", full);
        return;
    }

    do {
        if (fd.cFileName[0] == '.' && (!fd.cFileName[1] || fd.cFileName[1] == '.')) {
            continue;
        }

        if (++n > 300) {
            say(o, "... and more\n");
            break;
        }

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            say(o, "%s\\\n", fd.cFileName);
        } else {
            unsigned long long sz = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            say(o, "%s  %llu bytes\n", fd.cFileName, sz);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    if (!n) {
        say(o, "The folder is empty.\n");
    }
}

static void tool_read_file(const char *full, Out *o)
{
    FILE *f = fopen(full, "rb");
    char *buf;
    size_t n;
    int first = 1, room = o->max - 200;

    if (!f) {
        out_error(o, "%s cannot be opened.\n", full);
        return;
    }

    buf = (char *)malloc(4096);
    if (!buf) {
        fclose(f);
        out_error(o, "%s cannot be opened.\n", full);
        return;
    }

    while (o->n < room && (n = fread(buf, 1, 4096, f)) > 0) {
        if (first && memchr(buf, 0, n)) {
            out_error(o, "%s is not a text file.\n", full);
            break;
        }

        first = 0;
        say_n(o, buf, ((int)n > room - o->n) ? (room - o->n) : (int)n);
    }

    if (first && !o->n) {
        say(o, "The file is empty.\n");
    }

    if (o->n >= room) {
        say(o, "\n(only the beginning of the file)\n");
    }

    free(buf);
    fclose(f);
}

static void tool_write_file(const char *full, const char *args, Out *o)
{
    char *text = js_dup(js_get(args, "content"));
    FILE *f;
    size_t n;
    int ok;

    if (!text) {
        out_error(o, "\"content\" is missing.\n");
        return;
    }

    f = fopen(full, "wb");
    n = strlen(text);
    ok = f && (fwrite(text, 1, n, f) == n);

    if (f && fclose(f)) {
        ok = 0;
    }

    if (ok) {
        say(o, "Written: %s, %u bytes.\n", full, (unsigned)n);
    } else {
        out_error(o, "%s could not be written.\n", full);
    }

    free(text);
}

static void tool_files(const char *name, const char *args, Out *o)
{
    char full[520];
    char *path = js_dup(js_get(args, "path"));

    int is_write = !strcmp(name, "write_file");
    if (!path_ok(path, is_write, full, sizeof full, o)) {
        free(path);
        return;
    }

    if (!strcmp(name, "list_files")) {
        tool_list_files(full, o);
    } else if (!strcmp(name, "read_file")) {
        tool_read_file(full, o);
    } else {
        tool_write_file(full, args, o);
    }

    free(path);
}

/* ----------------------------------------------------------- running a tool */

static int hwnd_in_list(const unsigned __int64 *list, int count, unsigned __int64 hwnd)
{
    int i;
    for (i = 0; i < count; i++) {
        if (list[i] == hwnd) {
            return 1;
        }
    }
    return 0;
}

static void tool_open_app(const char *args, Out *o)
{
    char name[300], cmd[900];
    char *tree = ui_tree();
    unsigned __int64 before[64];
    int nb = 0, t;
    const char *w;

    js_text(js_get(args, "app"), name, sizeof name);

    if (!name[0]) {
        js_text(js_get(args, "name"), name, sizeof name);
    }

    if (!name[0]) {
        out_error(o, "\"app\" is missing.\n");
        free(tree);
        return;
    }

    if (tree) {
        list_windows(tree, NULL);
    }

    for (w = tree ? js_first(js_get(tree, "windows")) : NULL; w && nb < 64; w = js_next(w)) {
        before[nb++] = js_hex(js_get(w, "hwnd"));
    }
    free(tree);

    if (!find_app(name, cmd, sizeof cmd, o)) {
        return;
    }

    if (!start_program(cmd, NULL)) {
        out_error(o, "%s does not start (error %lu).\n", cmd, (unsigned long)GetLastError());
        return;
    }

    for (t = 0; t < 40 && !g_tool_stop; t++) { /* its window: up to 8 seconds */
        Sleep(200);

        if (!(tree = ui_tree())) {
            break;
        }

        for (w = js_first(js_get(tree, "windows")); w; w = js_next(w)) {
            char title[80];
            unsigned __int64 h = js_hex(js_get(w, "hwnd"));
            int pid = js_int(js_get(w, "pid"), 0);
            int win_num;
            js_text(js_get(w, "title"), title, sizeof title);

            if (hwnd_in_list(before, nb, h) || !title[0] || pid == (int)GetCurrentProcessId()) {
                continue;
            }

            win_num = win_number(h, pid, title);
            free(tree);

            if (!win_num) {
                return;
            }

            say(o, "Opened.\n");
            look_again(win_num, o);
            return;
        }
        free(tree);
    }
    out_error(o, "It was started, but no window has opened that can be used here.\n");
}

static void tool_problems(Out *o)
{
    char *b = (char *)malloc(16384);
    unsigned i, n = 0;
    for (i = 0; b && g_diag && i < 8 && g_diag(i, b, 16384); i++) {
        char exe[80], path[260], dll[80], fn[100], what[120];
        js_text(js_get(b, "exe"), exe, sizeof exe);
        js_text(js_get(b, "path"), path, sizeof path);
        js_text(js_get(b, "dll"), dll, sizeof dll);
        js_text(js_get(b, "fn"), fn, sizeof fn);
        js_text(js_get(b, "what"), what, sizeof what);
        n++;

        if (fn[0]) {
            say(o, "%s (%s) is missing the function %s of %s\n", exe, path, fn, dll);
        } else {
            say(o, "%s (%s) crashed: %s\n", exe, path, what);
        }
    }

    if (!n) {
        say(o, "No program has reported a problem since PetraOS started.\n");
    }

    free(b);
}

/* mode: 0 = C ident (alnum, _), 1 = pin name (alnum, _, -), 2 = file name (alnum, _, -, .) */
static int ident_ok(const char *s, int mode)
{
    if (!*s) {
        return 0;
    }

    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '_') {
            continue;
        }

        if (mode >= 1 && c == '-') {
            continue;
        }

        if (mode >= 2 && c == '.') {
            continue;
        }

        return 0;
    }
    return 1;
}

static void tool_click(int num, const char *args, Out *o)
{
    char btn[32];
    int kind = UI_IN_CLICK;
    js_text(js_get(args, "button"), btn, sizeof btn);

    if (!_stricmp(btn, "right")) {
        kind = UI_IN_RCLICK;
    } else if (!_stricmp(btn, "double")) {
        kind = UI_IN_DBLCLICK;
    }

    if (click_at(num, js_int(js_get(args, "item"), 0), js_int(js_get(args, "x"), -1),
                 js_int(js_get(args, "y"), -1), kind, o)) {
        look_again(num, o);
    }
}

static void tool_type_text(int num, const char *args, Out *o)
{
    char *t = js_dup(js_get(args, "text"));
    unsigned __int64 h = g_win[num - 1].hwnd;
    int item = js_int(js_get(args, "item"), 0);
    int i, ok = (t && t[0]);

    if (!ok) {
        out_error(o, "\"text\" is missing.\n");
    }

    if (ok && item > 0) {
        ok = click_at(num, item, -1, -1, UI_IN_CLICK, o);
        for (i = 0; ok && i < g_nitem; i++) {
            if (g_item[i].num == item && g_item[i].ctrl) {
                h = g_item[i].ctrl;
            }
        }
        Sleep(150);
    }

    if (ok) {
        if (!type_text(h, t)) {
            out_error(o, "The text did not reach the window.\n");
        }

        look_again(num, o);
    }

    free(t);
}

static void tool_press_key(int num, const char *args, Out *o)
{
    char key[64];
    js_text(js_get(args, "key"), key, sizeof key);

    if (press_key(g_win[num - 1].hwnd, key, o)) {
        look_again(num, o);
    } else if (!o->bad) {
        out_error(o, "The key did not reach the window.\n");
    }
}

static void tool_close_window(int num, Out *o)
{
    if (!g_ui_input(g_win[num - 1].hwnd, UI_IN_CLOSE, 0, 0)) {
        out_error(o, "The window did not close.\n");
    }

    look_again(num, o);
}

static void tool_run_command(const char *args, Out *o)
{
    char *cmd = js_dup(js_get(args, "command"));

    char *line = cmd ? (char *)malloc(strlen(cmd) + 40) : NULL;
    if (!line || !cmd[0]) {
        out_error(o, "\"command\" is missing.\n");
    } else {
        int code;
        sprintf(line, "C:\\PetraOS\\system\\cmd.exe /c %s", cmd);

        code = run_capture(line, NULL, 60, o);
        if (code == RUN_FAILED && !o->n) {
            out_error(o, "cmd.exe does not start.\n");
        } else if (!o->n) {
            say(o, "(no output)\n");
        }

        if (code >= 0) {
            say(o, "\nExit code %d\n", code);
        }
    }

    free(line);
    free(cmd);
}

static void tool_fix_program(const char *args, Out *o)
{
    char dll[80], fn[100], ret[32], cmd[512];
    js_text(js_get(args, "dll"), dll, sizeof dll);
    js_text(js_get(args, "function"), fn, sizeof fn);
    js_text(js_get(args, "returns"), ret, sizeof ret);

    if (!ident_ok(dll, 2) || !ident_ok(fn, 0)) {
        out_error(o,
                  "\"dll\" and \"function\" have to be names, as the tool problems lists them.\n");
    } else {
        const char *rp = js_ws(ret);
        long long rv = (*rp == '-') ? _strtoi64(rp, NULL, 0) : (long long)_strtoui64(rp, NULL, 0);
        int code;

        if (rv >= 0 && rp[0] == '0' && (rp[1] == 'x' || rp[1] == 'X')) {
            snprintf(cmd, sizeof cmd,
                     "C:\\PetraOS\\system\\shimfix.exe --dll %s --fn %s --ret 0x%llX", dll, fn,
                     (unsigned long long)rv);
        } else {
            snprintf(cmd, sizeof cmd,
                     "C:\\PetraOS\\system\\shimfix.exe --dll %s --fn %s --ret %lld", dll, fn, rv);
        }

        code = run_capture(cmd, NULL, 60, o);
        o->bad = (code != 0);
        say(o, code == 0 ? "The function is there now, for programs that are started from now on.\n"
                         : "It did not work.\n");
    }
}

static int tool_needs_window(const Call *c)
{
    return k_tools[c->tool].perm <= AIP_CONTROL && strcmp(c->name, "problems") != 0 &&
           strcmp(c->name, "open_app") != 0;
}

static void tool_run(const Call *c, Out *o)
{
    const char *a = c->args;
    char *tree = NULL;
    int num = 0;

    if (c->tool < 0) {
        int i;
        out_error(o, "There is no tool \"%s\". Tools:", c->name);
        for (i = 0; i < NTOOLS; i++) {
            say(o, " %s", k_tools[i].name);
        }
        say(o, "\n");
        return;
    }

    if (tool_needs_window(c)) {
        if (!(tree = ui_tree()) || !g_ui_input) {
            out_error(o, "The windows cannot be read.\n");
            free(tree);
            return;
        }

        if (!strcmp(c->name, "read_window") && read_terminal(tree, a, o)) {
            free(tree);
            return;
        }

        if (strcmp(c->name, "windows") != 0 && !(num = find_window(tree, a, o))) {
            free(tree);
            return;
        }
    }

    if (!strcmp(c->name, "windows")) {
        if (!list_windows(tree, o)) {
            say(o, "No window of another program is open.\n");
        }
    } else if (!strcmp(c->name, "read_window")) {
        read_window(tree, num, o);
    } else if (!strcmp(c->name, "problems")) {
        tool_problems(o);
    } else if (!strcmp(c->name, "open_app")) {
        tool_open_app(a, o);
    } else if (!strcmp(c->name, "click")) {
        tool_click(num, a, o);
    } else if (!strcmp(c->name, "type_text")) {
        tool_type_text(num, a, o);
    } else if (!strcmp(c->name, "press_key")) {
        tool_press_key(num, a, o);
    } else if (!strcmp(c->name, "close_window")) {
        tool_close_window(num, o);
    } else if (k_tools[c->tool].perm == AIP_FILES) {
        tool_files(c->name, a, o);
    } else if (!strcmp(c->name, "run_command")) {
        tool_run_command(a, o);
    } else if (!strcmp(c->name, "fix_program")) {
        tool_fix_program(a, o);
    }

    free(tree);
}

/* ----------------------------------------------------------- what the user reads */

/* Exact tool signature for history and approval cards, plus raw argument payload in detail. */
static void tool_describe(const Call *c, char *out_s, int cap, char **detail)
{
    const char *a = c->args, *n = c->name;
    char win[80] = "", s[200], t[120] = "";
    int for_approval = (detail != NULL);
    int num, item, i;

    if (detail) {
        *detail = NULL;
    }

    js_text(js_get(a, "window"), win, sizeof win);
    num = atoi(win);
    for (i = 0; !num && win[0] && i < g_nwin; i++) {
        if (ui_has(g_win[i].title, win)) {
            num = i + 1;
        }
    }

    if (num > 0 && num <= g_nwin) {
        scpy(win, g_win[num - 1].title, sizeof win);
    } else if (num > 0) {
        snprintf(win, sizeof win, "window #%d", num);
    }

    if (!win[0]) {
        scpy(win, "window", sizeof win);
    }

    if (c->tool < 0) {
        snprintf(out_s, (size_t)cap, "unknown tool: %s", n);
    } else if (!strcmp(n, "windows")) {
        scpy(out_s, "windows()", cap);
    } else if (!strcmp(n, "read_window")) {
        snprintf(out_s, (size_t)cap, "read_window(%s)", win);
    } else if (!strcmp(n, "problems")) {
        scpy(out_s, "problems() [PetraDiagQuery]", cap);
    } else if (!strcmp(n, "open_app")) {
        js_text(js_get(a, "app"), s, sizeof s);
        snprintf(out_s, (size_t)cap, "open_app(%s)", s);
    } else if (!strcmp(n, "click")) {
        int cx = js_int(js_get(a, "x"), -1), cy = js_int(js_get(a, "y"), -1);
        char btn[24] = "";
        js_text(js_get(a, "button"), btn, sizeof btn);
        item = js_int(js_get(a, "item"), 0);
        for (i = 0; i < g_nitem; i++) {
            if (g_item[i].num == item) {
                scpy(t, g_item[i].text, sizeof t);
            }
        }

        if (t[0]) {
            snprintf(out_s, (size_t)cap, "click(%s, item=%d \"%.48s\"%s%s)", win, item, t,
                     btn[0] ? ", " : "", btn);
        } else if (cx >= 0 && cy >= 0) {
            snprintf(out_s, (size_t)cap, "click(%s, x=%d, y=%d%s%s)", win, cx, cy,
                     btn[0] ? ", " : "", btn);
        } else {
            snprintf(out_s, (size_t)cap, "click(%s, item=%d)", win, item);
        }
    } else if (!strcmp(n, "type_text")) {
        item = js_int(js_get(a, "item"), 0);
        if (item > 0) {
            snprintf(out_s, (size_t)cap, "type_text(%s, item=%d)", win, item);
        } else {
            snprintf(out_s, (size_t)cap, "type_text(%s)", win);
        }

        if (for_approval) {
            *detail = js_dup(js_get(a, "text"));
        }
    } else if (!strcmp(n, "press_key")) {
        js_text(js_get(a, "key"), s, sizeof s);
        snprintf(out_s, (size_t)cap, "press_key(%s, %s)", win, s);
    } else if (!strcmp(n, "close_window")) {
        snprintf(out_s, (size_t)cap, "close_window(%s)", win);
    } else if (k_tools[c->tool].perm == AIP_FILES) {
        js_text(js_get(a, "path"), s, sizeof s);
        snprintf(out_s, (size_t)cap, "%s(%s)", n, s);

        if (for_approval && !strcmp(n, "write_file")) {
            *detail = js_dup(js_get(a, "content"));
        }
    } else if (!strcmp(n, "run_command")) {
        js_text(js_get(a, "command"), s, sizeof s);

        if (!for_approval) {
            snprintf(out_s, (size_t)cap, "run_command: %s", s);
        } else {
            scpy(out_s, "run_command (cmd.exe /c)", cap);
            *detail = js_dup(js_get(a, "command"));
        }
    } else {
        char ret[32] = "0";
        js_text(js_get(a, "function"), s, sizeof s);
        js_text(js_get(a, "dll"), t, sizeof t);
        js_text(js_get(a, "returns"), ret, sizeof ret);

        if (!ret[0]) {
            scpy(ret, "0", sizeof ret);
        }

        snprintf(out_s, (size_t)cap, "fix_program(%s!%s, ret=%s)", t, s, ret);

        if (for_approval) {
            *detail = (char *)malloc(220);
            if (*detail) {
                snprintf(*detail, 220, "shimfix.exe --dll %s --fn %s --ret %s", t, s, ret);
            }
        }
    }
}

/* ----------------------------------------------------------- calls in an answer */

/* Where the first call of an answer starts, or NULL. Small models sometimes leave the marks out. */
static const char *calls_start(const char *text)
{
    const char *t = strstr(text, "<tool_call>"), *p = js_ws(text);
    if (t) {
        return t;
    }

    if (!strncmp(p, "```json", 7)) {
        p = js_ws(p + 7);
    }

    return (!strncmp(p, "{\"name\"", 7) && strstr(p, "\"arguments\"")) ? js_ws(text) : NULL;
}

static int calls_parse(const char *text, Call *c, int max)
{
    const char *p = calls_start(text);
    int n = 0, i;
    while (p && n < max) {
        const char *open_brace = strchr(p, '{');
        const char *end_tag, *e, *v;
        char *one;

        if (!open_brace) {
            break;
        }

        end_tag =
            strstr(open_brace,
                   "</tool_call>"); /* a call that lacks a bracket must not run on into the text */
        e = end_tag ? end_tag : js_skip(open_brace);

        one = (char *)malloc((size_t)(e - open_brace) + 1);
        if (!one) {
            break;
        }

        memcpy(one, open_brace, (size_t)(e - open_brace));
        one[e - open_brace] = 0;

        memset(&c[n], 0, sizeof c[n]);
        c[n].tool = -1;
        js_text(js_get(one, "name"), c[n].name, sizeof c[n].name);
        for (i = 0; i < NTOOLS; i++) {
            if (!strcmp(k_tools[i].name, c[n].name)) {
                c[n].tool = i;
            }
        }

        v = js_get(one, "arguments");
        if (!v) {
            v = js_get(one, "parameters");
        }

        if (v && *v == '{') {
            size_t len = (size_t)(js_skip(v) - v);

            c[n].args = (char *)malloc(len + 1);
            if (c[n].args) {
                memcpy(c[n].args, v, len);
                c[n].args[len] = 0;
            }
        } else {
            c[n].args = v ? js_dup(v) : _strdup("{}"); /* some models send the object as a string */
        }

        free(one);

        if (!c[n].args) {
            break;
        }

        n++;
        p = strstr(e, "<tool_call>");
    }
    return n;
}

static void calls_free(Call *c, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        free(c[i].args);
        c[i].args = NULL;
    }
}

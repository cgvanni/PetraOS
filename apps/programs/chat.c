/* chat.c -- Petra AI: conversations with the AI service (ai.exe).
 *
 *   chat                     the window with all conversations
 *   chat --quick "question"  a small window with one answer (opened by Super+Space)
 *   chat --ask "question"    the window with all conversations, and a new one with this question
 *
 * A conversation is a file C:\Home\.petra\chats\<time>.txt with one line of JSON per message.
 * One thread per question reads the answer from the pipe and appends it below g_cs; the window
 * draws it. Nothing runs while no question is open.
 *
 * An answer can ask for tools (chat_tools.inl). Then the window goes through them one by one: it
 * asks the user where the settings say so, runs the tool on a thread, collects the results in one
 * message of role "tool", and asks the model again with it, until an answer needs no tool.
 */
#define _CRT_SECURE_NO_WARNINGS
#define MINI_HAVE_CRT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <windows.h>
#include <tlhelp32.h>
#include "ui_kit.h"
#include "ui_memo.h"
#include "ai_client.h"
#include "ai_defaults.h"

#define CHAT_DIR    "C:\\Home\\.petra\\chats"
#define SIDE_W      212
#define HEAD_H      54
#define MAX_CHATS   200
#define MAX_MSGS    400
#define MAX_MODELS  24
#define INPUT_CAP   16000
#define LINE_H      21
#define DETAILS_W   300
#define MAX_CALLS   6            /* tools in one answer */
#define WM_ANSWER   (WM_APP + 1) /* more text, or the end of an answer */
#define WM_TOOL     (WM_APP + 2) /* a tool has run; lParam: the ticket it belongs to */
#define TIMER_TOAST 1

#define CODE_ID_STRIDE  100
#define CODE_ID(m, i)   ((m) * CODE_ID_STRIDE + (i))
#define CODE_ID_MSG(id) ((id) / CODE_ID_STRIDE)
#define CODE_ID_IDX(id) ((id) % CODE_ID_STRIDE)

enum { FT_UI, FT_BOLD, FT_SM, FT_LG, FT_MONO, FT_COUNT };
enum {
    ID_NONE,
    ID_NEW,
    ID_CHAT,
    ID_DELETE,
    ID_PICKER,
    ID_MODEL,
    ID_SEND,
    ID_STOP,
    ID_COPY,
    ID_COPYCODE,
    ID_TOGGLE_EXPAND,
    ID_CLOUD,
    ID_SETTINGS,
    ID_CONTINUE,
    ID_CLOSE,
    ID_INPUT,
    ID_EXAMPLE,
    ID_DETAILS,
    ID_INSTR,
    ID_ALLOW,
    ID_ALLOWCHAT,
    ID_DENY
};
enum { R_PETRA, R_USER, R_TOOL }; /* Msg.role */
enum PermMode { PERM_OFF = 0, PERM_ASK = 1, PERM_ALLOW = 2 };
enum { PICK_SETTINGS_LINK = -2, PICK_CLOUD_SETUP = -3 };

enum {
    ASK_MAX_REQ_BYTES = 240000,   /* longest request accepted by the service */
    ASK_OLD_TOOL_THRESHOLD = 700, /* trim old tool responses longer than this */
    ASK_OLD_TOOL_KEEP = 500,      /* prefix bytes kept for trimmed old tool responses */
    ASK_OLD_TOOL_AGE = 3          /* how many messages back counts as old */
};

typedef struct Msg {
    int role;
    char *text; /* as the model gets it */
    int len, cap;
    int priv;      /* protected content is in it or before it: only for the model on this PC */
    char *note;    /* answer: its speed; tool: what was done, one line per call */
    int expanded;  /* 1 when thinking block or tool output is expanded */
    char from[48]; /* "On this PC", "Anthropic"; the error of a failed answer */
    int error;
} Msg;

typedef struct Chat {
    char file[40];
    char title[80];
} Chat;
typedef struct Hot {
    RECT r;
    int id, arg;
} Hot;

typedef struct ScrollState {
    int pos;      /* current scroll offset in pixels */
    int total;    /* total content height */
    int vis;      /* visible viewport height */
    int dragging; /* 1 while user drags the thumb */
    int drag_y;   /* mouse y when drag began */
    int drag_pos; /* scroll pos when drag began */
    RECT thumb;   /* last drawn scrollbar thumb */
} ScrollState;

/* The numbers of the last answer, as petrallm or the cloud provider reports them */
typedef struct Stats {
    int have, done;
    int prompt, tokens, ctx, n_ctx, dropped, gpu, cloud, first_ms;
    double read_ms, read_tps, write_ms, write_tps;
    char stop[12], model[128];
} Stats;

static int is_utf8_cont(unsigned char c) { return (c & 0xC0u) == 0x80u; }
static int clamp_int(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int scroll_max(const ScrollState *s) { return s->total > s->vis ? s->total - s->vis : 0; }
static void scroll_clamp(ScrollState *s) { s->pos = clamp_int(s->pos, 0, scroll_max(s)); }
static void scroll_clear_thumb(ScrollState *s) { memset(&s->thumb, 0, sizeof s->thumb); }
static void scroll_begin_drag(ScrollState *s, HWND hw, int y)
{
    s->dragging = 1;
    s->drag_y = y;
    s->drag_pos = s->pos;
    SetCapture(hw);
}
static void scroll_drag_to(ScrollState *s, int track_h, int y)
{
    int thumb_h = s->thumb.bottom - s->thumb.top;
    int travel = track_h - thumb_h;

    int max_sc = scroll_max(s);
    if (travel > 0 && max_sc > 0) {
        s->pos = s->drag_pos + (y - s->drag_y) * max_sc / travel;
    }

    s->pos = clamp_int(s->pos, 0, max_sc);
}

static HWND g_hwnd;
static HFONT g_f[FT_COUNT];
static int g_fh[FT_COUNT];
static int g_w, g_h, g_quick;
static HDC g_dc;
static HBITMAP g_bmp;
static int g_bw, g_bh;

static Chat g_chats[MAX_CHATS];
static int g_nchats, g_cur = -1;
static ScrollState g_side_sb;
static Msg g_msg[MAX_MSGS];
static int g_nmsg;
static char g_file[40]; /* of the open conversation; empty = not saved yet */
static ScrollState g_msg_sb;
static int g_stick = 1;

static char g_in[INPUT_CAP];
static UiMemo g_memo; /* the text box; its text is g_in */

static Hot g_hot[256];
static int g_nhot, g_hov_id, g_hov_arg = -1, g_mx = -1, g_my = -1;
static int g_picker, g_pick_scroll, g_pick_max_scroll;
static RECT g_pick_rect;
static char g_toast[60];
static int g_toast_id, g_toast_arg = -1;

static CRITICAL_SECTION g_cs;
static volatile LONG g_busy, g_cancel;
static LONG g_ticket; /* number of the question the window waits for */
static int g_loading; /* 1 while the model is loaded */

static Stats g_st;
static int g_details, g_show_stats = 1;
static ScrollState g_det_sb;

/* What is sent with a question */
static char g_sys[AI_SYSTEM_CAP * 2 + 6000];
static int g_max_tokens, g_context, g_ctx_cfg, g_steps_max;
static char g_temp[16];
static int g_perm[AIP_COUNT]; /* PermMode: PERM_OFF, PERM_ASK, PERM_ALLOW */
static int g_granted;         /* bits: "Allow in this chat" */
static int
    g_outside; /* the question came from the command line, so maybe from a program: ask always */

static AiModel g_models[MAX_MODELS];
static int g_nmodels, g_model_sel = -1, g_cloud_ready;
static char g_mode[16], g_provider[32];

static int ui_has(const char *s, const char *what) /* in any case */
{
    size_t n = strlen(what);
    for (; *s; s++) {
        if (!_strnicmp(s, what, n)) {
            return 1;
        }
    }
    return !n;
}

#include "chat_tools.inl"

/* The tools of the open answer */
static Call g_call[MAX_CALLS];
static int g_ncall, g_icall, g_step;
static int g_approve; /* 1 while the user is asked about g_call[g_icall] */
static volatile LONG g_tool_busy;
static Out g_tool_out;
static char g_label[400], g_ask_label[400];
static char *g_ask_detail;
static unsigned g_last_call[2]; /* hashes, to notice a model that goes in circles */

static int busy(void) { return g_busy || g_tool_busy || g_approve; }

/* ----------------------------------------------------------- messages and files */

static void msg_free(Msg *m)
{
    free(m->text);
    free(m->note);
    m->text = m->note = NULL;
}

static void msg_add(Msg *m, const char *s, int n)
{
    if (m->len + n + 1 > m->cap) {
        int cap = (m->len + n + 1) * 2 + 256;

        char *t = (char *)realloc(m->text, (size_t)cap);
        if (!t) {
            return;
        }

        m->text = t;
        m->cap = cap;
    }

    memcpy(m->text + m->len, s, (size_t)n);
    m->len += n;
    m->text[m->len] = 0;
}

static Msg *msg_new(int role)
{
    if (g_nmsg == MAX_MSGS) { /* the oldest question and answer make room */
        msg_free(&g_msg[0]);
        msg_free(&g_msg[1]);
        memmove(g_msg, g_msg + 2, sizeof g_msg[0] * (MAX_MSGS - 2));
        g_nmsg -= 2;
    }

    Msg *m = &g_msg[g_nmsg++];
    memset(m, 0, sizeof *m);
    m->role = role;
    m->priv = g_nmsg > 1 && m[-1].priv;
    msg_add(m, "", 0);
    return m;
}

static void msgs_clear(void)
{
    EnterCriticalSection(&g_cs);
    InterlockedExchange(&g_cancel, 1); /* an answer that still comes in belongs to nothing */
    g_ticket++;
    for (int i = 0; i < g_nmsg; i++) {
        msg_free(&g_msg[i]);
    }
    g_nmsg = 0;
    memset(&g_st, 0, sizeof g_st);
    LeaveCriticalSection(&g_cs);
    g_tool_stop = 1; /* so does a tool that still runs */
    g_approve = g_granted = g_step = 0;
    g_file[0] = 0;
    g_msg_sb.pos = 0;
    g_stick = 1;
}

static void title_from(const char *text, char *out, int cap)
{
    int o = 0;
    while (*text == ' ' || *text == '\n') {
        text++;
    }
    for (; *text && *text != '\n' && o + 1 < cap; text++) {
        out[o++] = *text;
    }
    out[o] = 0;

    if (!o) {
        scpy(out, "New chat", cap);
    }
}

static void chat_path(const char *file, char *out, int cap)
{
    snprintf(out, (size_t)cap, CHAT_DIR "\\%s", file);
}

static void load_chats(void)
{
    WIN32_FIND_DATAA fd;
    g_nchats = 0;

    HANDLE h = FindFirstFileA(CHAT_DIR "\\*.txt", &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        if (g_nchats == MAX_CHATS || strlen(fd.cFileName) >= sizeof g_chats[0].file) {
            continue;
        }

        Chat c;
        char path[320], line[600] = "", text[400];
        scpy(c.file, fd.cFileName, sizeof c.file);
        chat_path(c.file, path, sizeof path);

        FILE *f = fopen(path, "rb");
        if (!f) {
            continue;
        }

        size_t n = fread(line, 1, sizeof line - 1, f);
        line[n] = 0;
        fclose(f);
        ai_json_str(line, "content", text, sizeof text);
        title_from(text, c.title, sizeof c.title);
        int i = g_nchats++;
        while (i > 0 && strcmp(g_chats[i - 1].file, c.file) < 0) {
            g_chats[i] = g_chats[i - 1];
            i--;
        }
        g_chats[i] = c; /* the names are times: newest first */
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static void save_chat(void)
{
    char path[320];
    int is_new = !g_file[0];

    if (!g_nmsg) {
        return;
    }

    CreateDirectoryA("C:\\Home", NULL);
    CreateDirectoryA("C:\\Home\\.petra", NULL);
    CreateDirectoryA(CHAT_DIR, NULL);

    if (is_new) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        snprintf(g_file, sizeof g_file, "%04d%02d%02d-%02d%02d%02d-%03d.txt", t.wYear, t.wMonth,
                 t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    }

    chat_path(g_file, path, sizeof path);

    FILE *f = fopen(path, "wb");
    if (f) {
        for (int i = 0; i < g_nmsg; i++) {
            const Msg *m = &g_msg[i];
            if (m->error || !m->len) {
                continue;
            }

            int nl = m->note ? (int)strlen(m->note) : 0;
            char *e = (char *)malloc((size_t)m->len * 2 + 8);

            char *ne = (char *)malloc((size_t)nl * 2 + 8);
            if (e && ne) {
                ai_json_add(e, 0, m->len * 2 + 8, m->text, m->len);
                ai_json_add(ne, 0, nl * 2 + 8, nl ? m->note : "", nl);
                fprintf(f,
                        "{\"role\":\"%s\"%s,\"content\":\"%s\",\"from\":\"%s\",\"note\":\"%s\"}\n",
                        m->role == R_USER   ? "user"
                        : m->role == R_TOOL ? "tool"
                                            : "assistant",
                        m->priv ? ",\"private\":true" : "", e, m->from, ne);
            }

            free(e);
            free(ne);
        }
        fclose(f);
    }

    if (is_new) {
        load_chats();
        g_cur = -1;
        for (int i = 0; i < g_nchats; i++) {
            if (!strcmp(g_chats[i].file, g_file)) {
                g_cur = i;
            }
        }
    }
}

static void open_chat(int i)
{
    char path[320];

    if (i < 0 || i >= g_nchats) {
        return;
    }

    msgs_clear();
    g_cur = i;
    scpy(g_file, g_chats[i].file, sizeof g_file);
    chat_path(g_file, path, sizeof path);

    FILE *f = fopen(path, "rb");
    if (!f) {
        return;
    }

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *all = sz > 0 ? (char *)malloc((size_t)sz + 1) : NULL;

    char *text = sz > 0 ? (char *)malloc((size_t)sz + 1) : NULL;
    if (all && text) {
        size_t n = fread(all, 1, (size_t)sz, f);
        all[n] = 0;
        for (char *p = all; *p;) {
            char *nl = strchr(p, '\n');
            if (nl) {
                *nl = 0;
            }

            char role[16];

            if (ai_json_str(p, "content", text, (int)sz + 1)) {
                ai_json_str(p, "role", role, sizeof role);
                Msg *m = msg_new(!strcmp(role, "user")   ? R_USER
                                 : !strcmp(role, "tool") ? R_TOOL
                                                         : R_PETRA);
                msg_add(m, text, (int)strlen(text));

                if (js_get(p, "private")) {
                    m->priv = 1;
                }

                if (ai_json_str(p, "note", text, (int)sz + 1) && text[0]) {
                    m->note = _strdup(text);
                }

                ai_json_str(p, "from", m->from, sizeof m->from);
            }

            if (!nl) {
                break;
            }

            p = nl + 1;
        }
    }

    free(all);
    free(text);
    fclose(f);
}

/* ----------------------------------------------------------- the service */

/* The settings, models, and what goes with a question. Reads files only: the service starts with
 * the first question. */
static void load_status(void)
{
    static AiCfgText t;
    static char text[AI_SYSTEM_CAP];
    const AiFeature *ft = &k_ai_features[g_quick ? AIF_QUICK : AIF_CHAT];
    char key[40], key_val[16], ep_val[16];
    int any_tool_enabled = 0;
    int o;

    ai_cfg_read(&t);
    ai_mode(&t, g_mode, sizeof g_mode);
    ai_cfg_get(&t, "provider", g_provider, sizeof g_provider);

    if (!g_provider[0]) {
        scpy(g_provider, "local", sizeof g_provider);
    }

    ai_cfg_get(&t, "api_key", key_val, sizeof key_val);
    ai_cfg_get(&t, "endpoint", ep_val, sizeof ep_val);
    g_cloud_ready = (sicmp(g_provider, "local") != 0 && g_provider[0] != 0) &&
                    (sicmp(g_provider, "http") == 0 ? ep_val[0] != 0 : key_val[0] != 0);
    g_nmodels = ai_models(&t, g_models, MAX_MODELS, &g_model_sel);

    snprintf(key, sizeof key, "%s.max_tokens", ft->id);
    g_max_tokens = ai_cfg_int(&t, key, ft->max_tokens);
    snprintf(key, sizeof key, "%s.context", ft->id);
    g_context = ai_cfg_int(&t, key, ft->context);
    snprintf(key, sizeof key, "%s.temperature", ft->id);
    ai_cfg_get(&t, key, g_temp, sizeof g_temp);
    g_ctx_cfg = ai_cfg_int(&t, "ctx", 0);
    g_steps_max = ai_cfg_int(&t, "tools.steps", 20);
    g_show_stats = ai_cfg_int(&t, "show_stats", 1);

    for (int i = 0; i < AIP_COUNT; i++) {
        g_perm[i] = ai_cfg_permission(&t, k_ai_permissions[i].id);
        if (g_perm[i] != PERM_OFF) {
            any_tool_enabled = 1;
        }
    }

    snprintf(key, sizeof key, "%s.system", ft->id);
    ai_cfg_get_text(&t, key, ft->system, text, sizeof text);
    EnterCriticalSection(&g_cs);
    {
        SYSTEMTIME st;
        int has_w = (GetLogicalDrives() & (1u << ('W' - 'A'))) != 0;
        const char *p = text;
        GetLocalTime(&st);
        o = 0;
        while (*p && o + 64 < (int)sizeof g_sys) {
            if (strncmp(p, "{date}", 6) == 0) {
                o += snprintf(g_sys + o, sizeof g_sys - (size_t)o, "%04d-%02d-%02d", st.wYear,
                              st.wMonth, st.wDay);
                p += 6;
            } else if (strncmp(p, "{windows_drive}", 15) == 0) {
                if (has_w) {
                    o += snprintf(g_sys + o, sizeof g_sys - (size_t)o, "%s", AI_WINDOWS_DRIVE_NOTE);
                }

                p += 15;
            } else {
                g_sys[o++] = *p++;
            }
        }
        g_sys[o] = 0;
    }

    if (any_tool_enabled && !g_quick) {
        ai_cfg_get_text(&t, "tools.system", k_ai_tools_system, text, sizeof text);
        o += snprintf(g_sys + o, sizeof g_sys - (size_t)o, "\n\n%s\n\nTools:\n", text);
        for (int i = 0; i < NTOOLS && o + 400 < (int)sizeof g_sys; i++) {
            if (g_perm[k_tools[i].perm] != PERM_OFF) {
                o += snprintf(g_sys + o, sizeof g_sys - (size_t)o, "%s %s: %s\n", k_tools[i].name,
                              k_tools[i].args, k_tools[i].what);
            }
        }
    }

    LeaveCriticalSection(&g_cs);
}

static int g_open; /* an answer is not evaluated yet: answer_ended() */
typedef struct Ask {
    char *req;
    LONG ticket;
} Ask;
static int g_ask_cloud; /* the user sent this question to the cloud: so do its later steps */

/* Text for the open answer. 0 = nobody waits for it any more. */
static int answer_add(LONG ticket, const char *s, int error, const char *from)
{
    int ok = 0;
    EnterCriticalSection(&g_cs);

    if (ticket == g_ticket && g_nmsg && g_msg[g_nmsg - 1].role == R_PETRA) {
        Msg *m = &g_msg[g_nmsg - 1];

        if (s) {
            msg_add(m, s, (int)strlen(s));
        }

        if (error) {
            m->error = 1;
        }

        if (from) {
            scpy(m->from, from, sizeof m->from);
        }

        ok = 1;
    }

    LeaveCriticalSection(&g_cs);
    return ok;
}

static void format_error(const char *e, char *out, int cap)
{
    const char *hint = NULL;

    if (strstr(e, "no model found")) {
        hint = "No local GGUF model found in C:\\models. Add a model or configure a cloud provider "
               "in Settings -> Petra AI.";
    } else if (strstr(e, "could not be loaded")) {
        hint = "Failed to load the local GGUF model (insufficient memory or unreadable file).";
    } else if (strstr(e, "petrallm.exe")) {
        hint = "Failed to start the local inference server (petrallm.exe).";
    } else if (strstr(e, "context_full")) {
        hint = "Conversation exceeds the context window. Start a new chat or increase context size "
               "in Settings -> Petra AI.";
    } else if (strstr(e, "privacy_blocked")) {
        hint = "This chat is privacy-tainted (cloud AI blocked) and no local model is available.";
    } else if (strstr(e, "DNS") || strstr(e, "connect failed")) {
        hint = "Could not reach the cloud provider (network or DNS error).";
    }

    if (hint) {
        snprintf(out, (size_t)cap, "%s\nError: %s", hint, e);
    } else {
        snprintf(out, (size_t)cap, "%s", e);
    }
}

static const char *thousands(int n, char *b)
{
    char d[16];
    int l = snprintf(d, sizeof d, "%d", n), o = 0;
    for (int i = 0; i < l; i++) {
        if (i && (l - i) % 3 == 0 && d[i - 1] != '-') {
            b[o++] = ',';
        }

        b[o++] = d[i];
    }
    b[o] = 0;
    return b;
}

static double js_num(const char *line, const char *key, double def)
{
    const char *v = js_get(line, key);
    return v ? strtod(v, NULL) : def;
}

/* The line of numbers below the answer that has ended; call it within g_cs. */
static void stats_note(void)
{
    if (g_nmsg && g_msg[g_nmsg - 1].role == R_PETRA && g_st.tokens) {
        char n[200], a[20], b[20], c[20], d[20];

        if (g_st.cloud) {
            snprintf(n, sizeof n, "%.1f tok/s, %s tok   |   prompt %s tok, TTFT %.2f s",
                     g_st.write_tps, thousands(g_st.tokens, a), thousands(g_st.prompt, b),
                     g_st.first_ms / 1000.0);
        } else {
            snprintf(n, sizeof n,
                     "%.1f tok/s, %s tok   |   prefill %s tok @ %.0f tok/s   |   ctx %s/%s",
                     g_st.write_tps, thousands(g_st.tokens, a), thousands(g_st.prompt, b),
                     g_st.read_tps, thousands(g_st.ctx, c), thousands(g_st.n_ctx, d));
        }

        free(g_msg[g_nmsg - 1].note);
        g_msg[g_nmsg - 1].note = _strdup(n);
    }
}

/* The lines with numbers: {"stats":true,...} before the first word, "n" and "ms" with each piece
 * of text, {"done":true,...} at the end. */
static void stats_take(const char *l)
{
    const char *v;
    int done = js_get(l, "done") != NULL;
    EnterCriticalSection(&g_cs);

    if (js_get(l, "stats") || done) {
        g_st.have = 1;
        g_st.prompt = (int)js_num(l, "prompt_tokens", g_st.prompt);
        g_st.read_ms = js_num(l, "prefill_ms", g_st.read_ms);
        g_st.read_tps = js_num(l, "prefill_tok_s", g_st.read_tps);
        g_st.n_ctx = (int)js_num(l, "n_ctx", g_st.n_ctx);
        g_st.dropped = (int)js_num(l, "dropped", g_st.dropped);
        g_st.ctx = (int)js_num(l, "ctx_used", g_st.prompt);
    }

    if ((v = js_get(l, "n")) != NULL) {
        g_st.tokens = (int)strtol(v, NULL, 10);

        g_st.write_ms = js_num(l, "ms", 0);
        if (g_st.tokens > 1 && g_st.write_ms > 0) {
            g_st.write_tps = (g_st.tokens - 1) * 1000.0 / g_st.write_ms;
        }

        g_st.ctx = g_st.prompt + g_st.tokens;
    }

    if (done) {
        g_st.done = 1;
        g_st.tokens = (int)js_num(l, "tokens", g_st.tokens);
        g_st.write_ms = js_num(l, "decode_ms", g_st.write_ms);
        g_st.write_tps = js_num(l, "tok_s", g_st.write_tps);
        g_st.first_ms = (int)js_num(l, "first_ms", g_st.read_ms);
        g_st.gpu = (v = js_get(l, "gpu")) != NULL && *v == 't';
        g_st.cloud = strstr(l, "\"backend\":\"cloud\"") != NULL;
        js_text(js_get(l, "stop"), g_st.stop, sizeof g_st.stop);
        js_text(js_get(l, "model"), g_st.model, sizeof g_st.model);
        stats_note();
    }

    LeaveCriticalSection(&g_cs);
}

static DWORD WINAPI ask_thread(LPVOID arg)
{
    Ask *a = (Ask *)arg;
    static char line[300000];
    char val[1024];
    int n = 0, done = 0, got_any = 0;

    HANDLE h = ai_connect(1);
    if (h == INVALID_HANDLE_VALUE) {
        answer_add(
            a->ticket,
            "Failed to connect to the AI service (ai.exe).\nError: could not open service pipe.", 1,
            NULL);
    } else if (!ai_send(h, a->req, (int)strlen(a->req))) {
        answer_add(a->ticket,
                   "Connection to the AI service (ai.exe) was lost.\nError: service write failed.",
                   1, NULL);
    } else {
        while (!done && !g_cancel) {
            DWORD avail = 0, got = 0;
            if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) {
                break;
            }

            if (!avail) {
                Sleep(12);
                continue;
            }

            if (avail > sizeof line - 1 - (DWORD)n) {
                avail = (DWORD)(sizeof line - 1 - (size_t)n);
            }

            if (!ReadFile(h, line + n, avail, &got, NULL) || !got) {
                break;
            }

            n += (int)got;
            line[n] = 0;
            char *p = line, *nl;
            while ((nl = strchr(p, '\n')) != NULL) {
                *nl = 0;
                const char *dv = js_get(p, "delta");

                if (a->ticket == g_ticket) {
                    stats_take(p);
                }

                if (dv) {
                    char *d = js_dup(dv);
                    g_loading = 0;
                    got_any = 1;

                    if (!answer_add(a->ticket, d ? d : "", 0, NULL)) {
                        done = 1;
                    }

                    free(d);
                } else if (ai_json_str(p, "error", val, sizeof val)) {
                    char eb[1280];
                    format_error(val, eb, sizeof eb);
                    answer_add(a->ticket, got_any ? "\n\n" : "", 0, NULL);
                    answer_add(a->ticket, eb, 1, NULL);
                    done = 1;
                } else if (strstr(p, "\"notice\":\"loading\"")) {
                    g_loading = 1;
                } else if (strstr(p, "\"done\":true")) {
                    ai_json_str(p, "provider", val, sizeof val);
                    answer_add(a->ticket, NULL, 0,
                               strstr(p, "\"cloud\"") ? ai_provider_name(val) : "Local");
                    done = 1;
                }

                p = nl + 1;
            }
            n = (int)strlen(p);
            memmove(line, p, (size_t)n + 1);

            if (n >= (int)sizeof line - 1) {
                n = 0; /* no line is that long: skip it */
            }

            PostMessageA(g_hwnd, WM_ANSWER, 0, 0);
        }
        EnterCriticalSection(&g_cs);

        if (!done && g_cancel && a->ticket == g_ticket &&
            g_st.tokens) { /* the Stop button: nobody sends the last line */
            g_st.done = 1;
            g_st.first_ms = (int)g_st.read_ms;
            scpy(g_st.stop, "cancelled", sizeof g_st.stop);
            stats_note();
        }

        LeaveCriticalSection(&g_cs);

        if (!done && !g_cancel) {
            answer_add(a->ticket, got_any ? "\n\nThe answer was cut off." : "The AI service ended.",
                       1, NULL);
        }
    }

    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h); /* also stops the model when it still writes */
    }

    g_loading = 0;
    LONG ticket = a->ticket;
    free(a->req);
    free(a);
    InterlockedExchange(&g_busy, 0);
    PostMessageA(g_hwnd, WM_ANSWER, 1, (LPARAM)ticket);
    return 0;
}

static const char *skip_think(const char *t)
{
    const char *o = strstr(t, "<think>"), *e = strstr(t, "</think>");
    if (e && (!o || o < e)) {
        e += 8;
        while (*e == '\n' || *e == ' ') {
            e++;
        }
        return e;
    }

    return o ? "" : t;
}

/* Asks the last question of the conversation; cloud: the user allowed it for this question. */
static void ask(int cloud)
{
    g_ask_cloud = cloud;

    if (InterlockedCompareExchange(&g_busy, 1, 0)) {
        return;
    }

    load_status();

    int q = g_nmsg - 1;
    int sl = (int)strlen(g_sys);
    int size = 1024 + sl * 2;
    for (int i = 0; i < g_nmsg; i++) {
        size += g_msg[i].len * 2 + 64;
    }
    size += g_msg[q].len * 2;

    if (size > ASK_MAX_REQ_BYTES) {
        size = ASK_MAX_REQ_BYTES;
    }

    Ask *a = (Ask *)malloc(sizeof *a);

    char *r = (char *)malloc((size_t)size);
    if (!a || !r) {
        free(a);
        free(r);
        g_busy = 0;
        return;
    }

    const char *route_flag = "";

    if (g_msg[q].priv) {
        route_flag = ",\"private\":true";
    } else if (cloud) {
        route_flag = ",\"cloud\":true";
    }

    int o = snprintf(
        r, (size_t)size, "{\"feature\":\"%s\",\"tier\":\"auto\",\"max_tokens\":%d,\"context\":%d%s",
        k_ai_features[g_quick ? AIF_QUICK : AIF_CHAT].id, g_max_tokens, g_context, route_flag);

    if (g_temp[0]) {
        o += snprintf(r + o, (size_t)(size - o), ",\"temperature\":%.2f", strtod(g_temp, NULL));
    }

    o += snprintf(r + o, (size_t)(size - o), ",\"system\":\"");
    o = ai_json_add(r, o, size - 64, g_sys, sl);
    o += snprintf(r + o, (size_t)(size - o), "\",\"prompt\":\"");
    o = ai_json_add(r, o, size - 64, g_msg[q].text, g_msg[q].len);
    o += snprintf(r + o, (size_t)(size - o), "\",\"messages\":[");

    /* Include as many recent messages as fit in the remaining request budget. */
    int first = q;
    int room = size - o - g_msg[q].len * 2 - 256;
    while (first > 0) {
        int need = g_msg[first - 1].len * 2 + 64;
        if (room - need <= 0) {
            break;
        }

        room -= need;
        first--;
    }
    while (first < q && g_msg[first].role != R_USER) {
        first++;
    }

    for (int i = first, sent = 0; i <= q; i++) {
        const Msg *m = &g_msg[i];
        int is_assistant = (m->role == R_PETRA);
        const char *content = is_assistant ? skip_think(m->text) : m->text;
        int content_len = (int)strlen(content);
        int is_old_tool =
            (m->role == R_TOOL && i < q - ASK_OLD_TOOL_AGE && content_len > ASK_OLD_TOOL_THRESHOLD);

        if (m->error || !content[0]) {
            continue;
        }

        o += snprintf(r + o, (size_t)(size - o), "%s{\"role\":\"%s\",\"content\":\"",
                      sent++ ? "," : "", is_assistant ? "assistant" : "user");
        /* What a window showed long ago is not worth its full context budget. */
        o = ai_json_add(r, o, size - 80, content, is_old_tool ? ASK_OLD_TOOL_KEEP : content_len);

        if (is_old_tool) {
            static const char k_short_tail[] = "\n(shortened)\n</tool_response>";
            o = ai_json_add(r, o, size - 32, k_short_tail, (int)(sizeof k_short_tail - 1));
        }

        o += snprintf(r + o, (size_t)(size - o), "\"}");
    }
    snprintf(r + o, (size_t)(size - o), "]}\n");

    EnterCriticalSection(&g_cs);
    msg_new(R_PETRA);
    memset(&g_st, 0, sizeof g_st);
    LeaveCriticalSection(&g_cs);

    a->req = r;
    a->ticket = ++g_ticket;
    g_open = 1;
    InterlockedExchange(&g_cancel, 0);
    g_stick = !g_quick; /* a short answer is read from its start */

    HANDLE t = CreateThread(NULL, 0, ask_thread, a, 0, NULL);
    if (t) {
        CloseHandle(t);
    } else {
        free(r);
        free(a);
        g_busy = 0;
        answer_add(g_ticket, "There is not enough memory for this question.", 1, NULL);
    }
}

static void send_text(const char *text)
{
    while (*text == ' ' || *text == '\n') {
        text++;
    }

    if (!*text || busy()) {
        return;
    }

    if (g_nmsg && g_msg[g_nmsg - 1].error) { /* a failed question is not part of the talk */
        msg_free(&g_msg[--g_nmsg]);

        if (g_nmsg && g_msg[g_nmsg - 1].role == R_USER) {
            msg_free(&g_msg[--g_nmsg]);
        }
    }

    Msg *m = msg_new(R_USER);
    msg_add(m, text, (int)strlen(text));
    g_step = 0;
    g_last_call[0] = g_last_call[1] = 0;
    g_ask_cloud = 0;
    save_chat();
    ask(0);
}

/* ----------------------------------------------------------- tools of an answer */

static void act(int id, int arg);
static void next_call(void);

static int effective_context_size(void)
{
    if (g_st.n_ctx) {
        return g_st.n_ctx;
    }

    if (g_context) {
        return g_context;
    }

    if (g_ctx_cfg) {
        return g_ctx_cfg;
    }

    return 8192;
}

static unsigned hash_str(const char *s)
{
    unsigned h = 0;
    for (; s && *s; s++) {
        h = h * 31u + (unsigned char)*s;
    }
    return h;
}

static DWORD WINAPI tool_thread(LPVOID arg)
{
    tool_run(&g_call[g_icall], &g_tool_out);
    PostMessageA(g_hwnd, WM_TOOL, 0, (LPARAM)arg);
    return 0;
}

/* Adds the result of the current call to the open tool message. */
static void call_done(const char *result, const char *label)
{
    EnterCriticalSection(&g_cs);

    if (g_nmsg && g_msg[g_nmsg - 1].role == R_TOOL) {
        Msg *m = &g_msg[g_nmsg - 1];
        size_t have = m->note ? strlen(m->note) : 0;

        char *n = (char *)realloc(m->note, have + strlen(label) + 2);
        if (n) {
            sprintf(n + have, "%s%s", have ? "\n" : "", label);
            for (char *p = n + have + (have ? 1 : 0); *p; p++) {
                if (*p == '\n') {
                    *p = ' ';
                }
            }
            m->note = n;
        }

        msg_add(m, "<tool_response>\n", 16);
        msg_add(m, result, (int)strlen(result));
        msg_add(m, "\n</tool_response>\n", 18);
    }

    LeaveCriticalSection(&g_cs);
}

/* Starts g_call[g_icall] on a worker thread. Returns 1 if started, 0 if thread creation failed. */
static int start_call(void)
{
    HANDLE t;
    free(g_tool_out.s);
    memset(&g_tool_out, 0, sizeof g_tool_out);
    g_run_priv = g_nmsg && g_msg[g_nmsg - 1].priv;
    /* Characters budget: roughly a fifth of the context window. */
    g_tool_out.max = clamp_int(effective_context_size() * 3 / 4, 1500, 12000);
    tool_describe(&g_call[g_icall], g_label, sizeof g_label, NULL);
    scpy(g_ask_label, g_label, sizeof g_ask_label);
    g_approve = 0;
    g_tool_stop = 0;
    InterlockedExchange(&g_tool_busy, 1);

    t = CreateThread(NULL, 0, tool_thread, (LPVOID)(INT_PTR)g_ticket, 0, NULL);
    if (t) {
        CloseHandle(t);
        return 1;
    }

    InterlockedExchange(&g_tool_busy, 0);
    call_done("There is not enough memory.", g_label);
    return 0;
}

/* Advances through g_call[] until a tool runs, awaits user approval, or all finish. */
static void next_call(void)
{
    while (g_icall < g_ncall) {
        const Call *c = &g_call[g_icall];
        int p = (c->tool < 0) ? -1 : k_tools[c->tool].perm;

        if (p >= 0 && g_perm[p] == PERM_OFF) {
            char label[440], desc[400];
            tool_describe(c, desc, sizeof desc, NULL);
            snprintf(label, sizeof label, "Not allowed (disabled): %s", desc);
            call_done("This tool category is disabled in Settings -> Petra AI.", label);
            g_icall++;
            continue;
        }

        if (p < 0 || (g_perm[p] == PERM_ALLOW && !g_outside) || (g_granted & (1 << p))) {
            if (start_call()) {
                return;
            }

            g_icall++;
            continue;
        }

        free(g_ask_detail);
        g_ask_detail = NULL;
        tool_describe(c, g_ask_label, sizeof g_ask_label, &g_ask_detail);
        g_approve = 1;
        /* The program that the last step opened may lie on top of the question. */
        SetWindowPos(g_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return;
    }

    calls_free(g_call, g_ncall);
    g_ncall = 0;
    save_chat();
    ask(g_ask_cloud);
}

/* yes: 0 = refuse, 1 = this once, 2 = this kind of step in this chat */
static void answer_call(int yes)
{
    if (!g_approve) {
        return;
    }

    g_approve = 0;

    if (yes) {
        if (yes == 2 && g_call[g_icall].tool >= 0) {
            g_granted |= (1 << k_tools[g_call[g_icall].tool].perm);
        }

        if (!start_call()) {
            g_icall++;
            next_call();
        }

        return;
    }

    for (; g_icall < g_ncall; g_icall++) { /* the ones after it built on it */
        char l[440], d[400];
        tool_describe(&g_call[g_icall], d, sizeof d, NULL);
        snprintf(l, sizeof l, "Not allowed: %s", d);
        call_done("The user refused this step.", l);
    }
    next_call();
}

static void agent_note(const char *s)
{
    EnterCriticalSection(&g_cs);
    Msg *m = msg_new(R_PETRA);
    msg_add(m, s, (int)strlen(s));
    m->error = 1;
    LeaveCriticalSection(&g_cs);
}

/* An answer is complete: does it ask for tools? */
static void answer_ended(void)
{
    Msg *m = g_nmsg ? &g_msg[g_nmsg - 1] : NULL;
    unsigned h;

    if (!g_open) {
        return;
    }

    g_open = 0;

    if (!m || m->role != R_PETRA || m->error || g_cancel) {
        return;
    }

    g_ncall = calls_parse(skip_think(m->text), g_call, MAX_CALLS);
    g_icall = 0;

    if (!g_ncall) {
        return;
    }

    if (g_quick) {
        act(ID_CONTINUE, 0); /* questions to the user need the large window */
    }

    h = hash_str(calls_start(skip_think(g_msg[g_nmsg - 1].text)));
    if (++g_step > g_steps_max || (h == g_last_call[0] && h == g_last_call[1])) {
        calls_free(g_call, g_ncall);
        g_ncall = 0;
        agent_note(g_step > g_steps_max ? "Stopped: maximum tool steps reached (adjust in Settings "
                                          "-> System Prompts -> Tools)."
                                        : "Stopped: repeated identical tool call.");
        return;
    }

    g_last_call[1] = g_last_call[0];
    g_last_call[0] = h;
    EnterCriticalSection(&g_cs);
    msg_new(R_TOOL);
    LeaveCriticalSection(&g_cs);
    next_call();
}

static void stop_all(void)
{
    InterlockedExchange(&g_cancel, 1);
    g_tool_stop = 1;

    if (g_approve) {
        g_approve = 0;
        calls_free(g_call, g_ncall);
        g_ncall = 0;

        if (g_nmsg && g_msg[g_nmsg - 1].role == R_TOOL && !g_msg[g_nmsg - 1].note) {
            msg_free(&g_msg[--g_nmsg]);
        }
    }
}

/* ----------------------------------------------------------- drawing */

static void font(int f) { SelectObject(g_dc, g_f[f]); }
static int tw(int f, const char *s, int n)
{
    font(f);
    return ui_text_wn(g_dc, s, n, 8);
}
static void text(int f, int x, int y, const char *s, int n, COLORREF c)
{
    font(f);
    SetTextColor(g_dc, c);
    TextOutA(g_dc, x, y, s, n);
}

static void hot(int x0, int y0, int x1, int y1, int id, int arg)
{
    if (g_nhot == 256) {
        return;
    }

    Hot *h = &g_hot[g_nhot++];
    h->r.left = x0;
    h->r.top = y0;
    h->r.right = x1;
    h->r.bottom = y1;
    h->id = id;
    h->arg = arg;
}
static int hov(int id, int arg) { return g_hov_id == id && g_hov_arg == arg; }

static int button(int x, int y, const char *label, int primary, int id, int arg)
{
    int f = primary ? FT_BOLD : FT_UI, w = tw(f, label, mlen(label)) + 26, h = hov(id, arg);

    if (primary) {
        round_fill(g_dc, x, y, x + w, y + 30, 7, h ? C_LAVENDER : C_MAUVE);
    } else {
        round_r(g_dc, x, y, x + w, y + 30, 7, h ? C_SURFACE1 : C_SURFACE0, C_SURFACE1);
    }

    text(f, x + 13, y + (30 - g_fh[f]) / 2, label, mlen(label), primary ? C_CRUST : C_TEXT);
    hot(x, y, x + w, y + 30, id, arg);
    return w;
}

static void spark(int cx, int cy, int r, COLORREF c)
{
    for (int i = -r; i <= r; i++) {
        int a = r - (i < 0 ? -i : i), k = a * a / (2 * r);
        fill_r(g_dc, cx - k, cy + i, cx + k + 1, cy + i + 1, c);
        fill_r(g_dc, cx + i, cy - k, cx + i + 1, cy + k + 1, c);
    }
}

static void draw_icon_x(int x, int y, COLORREF col)
{
    for (int k = 0; k < 7; k++) {
        fill_r(g_dc, x + 2 + k, y + 6 + k, x + 4 + k, y + 7 + k, col);
        fill_r(g_dc, x + 8 - k, y + 6 + k, x + 10 - k, y + 7 + k, col);
    }
}

static void draw_icon_check(int x, int y, COLORREF col)
{
    for (int k = 0; k < 9; k++) {
        int d = (k < 3) ? k : (5 - k + 1);
        fill_r(g_dc, x + 1 + k, y + 8 + d, x + 2 + k, y + 11 + d, col);
    }
}

#define MAX_WORD_SPANS 16

typedef struct WordSpan {
    int font;
    int offset;
    int len;
    int width;
} WordSpan;

/* Splits one space-delimited word into styled font spans (**bold** and `code`),
 * measuring each span and advancing *pos past the word. Returns the span count. */
static int measure_word_spans(const char *s, int n, int base_font, int *pos, int *bold, int *code,
                              WordSpan *spans, int *word_width)
{
    int count = 0;
    int total_w = 0;
    int span_start = *pos;
    int cur = *pos;

    for (;; cur++) {
        int at_end = (cur >= n || s[cur] == ' ');
        int is_bold_tok = !at_end && !*code && cur + 1 < n && s[cur] == '*' && s[cur + 1] == '*';
        int is_code_tok = !at_end && s[cur] == '`';

        if (!at_end && !is_bold_tok && !is_code_tok && count < MAX_WORD_SPANS - 1) {
            continue;
        }

        if (cur > span_start) {
            int span_font = *code ? FT_MONO : (*bold ? FT_BOLD : base_font);
            int span_len = cur - span_start;
            int span_w = tw(span_font, s + span_start, span_len);
            spans[count].font = span_font;
            spans[count].offset = span_start;
            spans[count].len = span_len;
            spans[count].width = span_w;
            total_w += span_w;
            count++;
        }

        if (at_end) {
            break;
        }

        if (is_bold_tok) {
            *bold = !*bold;
            cur++;
        } else if (is_code_tok) {
            *code = !*code;
        } else {
            break;
        }

        span_start = cur + 1;
    }

    *pos = cur;
    *word_width = total_w;
    return count;
}

/* Draws text with line breaks between words, in width w; **bold** and `code` get their font.
 * Returns the y below it. draw = 0 only measures. */
static int flow(int x, int y, int w, const char *s, int n, COLORREF col, int base_font, int draw)
{
    int cur_x = 0, pos = 0, space_w = tw(base_font, " ", 1), bold = 0, code = 0;

    while (pos < n) {
        WordSpan spans[MAX_WORD_SPANS];
        int word_w = 0;
        int nspans;

        if (s[pos] == ' ') {
            if (cur_x) {
                cur_x += space_w;
            }

            pos++;
            continue;
        }

        nspans = measure_word_spans(s, n, base_font, &pos, &bold, &code, spans, &word_w);

        if (cur_x && cur_x + word_w > w) {
            cur_x = 0;
            y += LINE_H;
        }

        for (int k = 0; k < nspans; k++) {
            const char *run = s + spans[k].offset;
            int left = spans[k].len;
            int run_w = spans[k].width;
            while (cur_x + run_w > w && left > 1) { /* longer than a line: break it anywhere */
                int take = left;
                while (take > 1 && (cur_x + tw(spans[k].font, run, take) > w ||
                                    is_utf8_cont((unsigned char)run[take]))) {
                    take--;
                }

                if (draw && y > -LINE_H && y < g_h) {
                    text(spans[k].font, x + cur_x, y, run, take, col);
                }

                run += take;
                left -= take;
                run_w = tw(spans[k].font, run, left);
                cur_x = 0;
                y += LINE_H;
            }

            if (draw && y > -LINE_H && y < g_h) {
                text(spans[k].font, x + cur_x, y, run, left, col);
            }

            cur_x += run_w;
        }
    }
    return y + LINE_H;
}

/* Measures or draws wrapped monospace lines inside a code block.
 * Returns the number of visual lines (at least 1). */
static int layout_code_lines(int x, int y_start, int line_h, int cols_fit, const char *body,
                             int len, int draw)
{
    int vlines = 0;
    int ly = y_start;
    const char *p = body;
    const char *end = body + len;

    while (p <= end) {
        const char *q = p;
        int line_len;
        while (q < end && *q != '\n') {
            q++;
        }

        line_len = (int)(q - p);
        if (!line_len) {
            vlines++;
            ly += line_h;
        } else {
            for (int off = 0; off < line_len;) {
                int take = (line_len - off > cols_fit) ? cols_fit : (line_len - off);
                if (off + take < line_len) {
                    while (take > 1 && is_utf8_cont((unsigned char)p[off + take])) {
                        take--;
                    }
                }

                if (draw && ly > -line_h && ly < g_h) {
                    text(FT_MONO, x, ly, p + off, take, C_TEXT);
                }

                vlines++;
                ly += line_h;
                off += take;
            }
        }

        if (q >= end) {
            break;
        }

        p = q + 1;
    }
    return vlines < 1 ? 1 : vlines;
}

static int render_code_block(int x, int y, int w, const char *fence_line, int fence_len,
                             const char *body, int body_len, int msg_idx, int block_idx, int draw)
{
    int lh = g_fh[FT_MONO] + 2;
    int hdr = 28;
    int cw, fit, vlines, h;

    font(FT_MONO);
    cw = ui_text_wn(g_dc, "M", 1, 8);

    fit = cw > 0 ? (w - 32) / cw : 80;
    if (fit < 12) {
        fit = 12;
    }

    vlines = layout_code_lines(x + 16, y + hdr + 8, lh, fit, body, body_len, 0);
    h = hdr + vlines * lh + 16;

    if (draw && y < g_h && y + h > 0) {
        round_r(g_dc, x, y, x + w, y + h, 8, C_CRUST, C_SURFACE0);
        fill_r(g_dc, x + 1, y + hdr, x + w - 1, y + hdr + 1, C_SURFACE0);
        {
            char lang[28];
            int ll = fence_len - 3;
            while (ll > 0 && (fence_line[3 + ll - 1] == ' ' || fence_line[3 + ll - 1] == '\r')) {
                ll--;
            }

            if (ll > (int)sizeof lang - 1) {
                ll = (int)sizeof lang - 1;
            }

            memcpy(lang, fence_line + 3, (size_t)ll);
            lang[ll] = 0;

            if (lang[0]) {
                text(FT_SM, x + 14, y + (hdr - g_fh[FT_SM]) / 2, lang, ll, C_OVERLAY1);
            }
        }
        {
            int cid = CODE_ID(msg_idx, block_idx);
            int copied = g_toast[0] && g_toast_id == ID_COPYCODE && g_toast_arg == cid;
            const char *lb = copied ? g_toast : "Copy";
            int lblen = mlen(lb), bw = tw(FT_SM, lb, lblen) + 16, on = hov(ID_COPYCODE, cid);
            round_fill(g_dc, x + w - bw - 8, y + 4, x + w - 8, y + 24, 5,
                       on ? C_SURFACE1 : C_SURFACE0);
            text(FT_SM, x + w - bw, y + 4 + (20 - g_fh[FT_SM]) / 2, lb, lblen,
                 copied ? C_GREEN : C_SUBTEXT);
            hot(x + w - bw - 8, y + 4, x + w - 8, y + 24, ID_COPYCODE, cid);
        }
        layout_code_lines(x + 16, y + hdr + 8, lh, fit, body, body_len, 1);
    }

    return y + h + 8;
}

/* An answer: paragraphs, headings, lists and code blocks. */
static int rich(int x, int y, int w, const char *s, int msg, int draw)
{
    int code = 0;
    while (*s) {
        const char *nl = strchr(s, '\n');

        int n = nl ? (int)(nl - s) : (int)strlen(s);
        if (n >= 3 && !strncmp(s, "```", 3)) {
            const char *b = nl ? nl + 1 : s + n;
            const char *e = strstr(b, "\n```");

            if (!strncmp(b, "```", 3)) {
                e = b;
            }

            int len = e ? (int)(e - b) : (int)strlen(b);
            y = render_code_block(x, y, w, s, n, b, len, msg, code++, draw);

            if (!e) {
                break;
            }

            s = strchr(e == b ? e : e + 1, '\n');
            if (!s) {
                break;
            }

            s++;
            continue;
        }

        if (!n) {
            y += 9;
        } else if (*s == '#') {
            const char *p = s;
            while (*p == '#' || *p == ' ') {
                p++;
            }
            y = flow(x, y + 3, w, p, n - (int)(p - s), C_TEXT, FT_BOLD, draw) + 2;
        } else {
            int ind = 0;
            const char *p = s;
            while (p < s + n && *p == ' ') {
                p++;
            }

            if ((*p == '-' || *p == '*') && p[1] == ' ') {
                ind = 16 + (int)(p - s) * 6;

                if (draw && y > -LINE_H && y < g_h) {
                    round_fill(g_dc, x + ind - 11, y + 8, x + ind - 6, y + 13, 2, C_OVERLAY1);
                }

                p += 2;
            }

            y = flow(x + ind, y, w - ind, p, n - (int)(p - s), C_TEXT, FT_UI, draw);
        }

        if (!nl) {
            break;
        }

        s = nl + 1;
    }
    return y;
}

/* Finds code block number k of a message, for the Copy button. */
static const char *code_block(const char *s, int k, int *len)
{
    while ((s = strstr(s, "```")) != NULL) {
        const char *b = strchr(s, '\n');
        if (!b) {
            return NULL;
        }

        const char *e = strstr(b, "\n```");
        *len = e ? (int)(e - b - 1) : (int)strlen(b + 1);

        if (!k--) {
            return *len > 0 ? b + 1 : NULL;
        }

        if (!e) {
            return NULL;
        }

        s = e + 4;
    }
    return NULL;
}

static int tool_line_failed(const char *line)
{
    return !strncmp(line, "Not allowed", 11) || !strncmp(line, "Did not work", 12) ||
           !strncmp(line, "Stopped", 7);
}

static int layout_tool_output(int x, int y0, int w, const char *raw, int draw)
{
    int lh = g_fh[FT_MONO] + 2;
    int y = y0 + 8;
    const char *s, *nl;
    for (s = raw; s && *s; s = nl ? nl + 1 : NULL) {
        int n = (nl = strchr(s, '\n')) ? (int)(nl - s) : (int)strlen(s);

        if (!strncmp(s, "<tool_response>", 15) || !strncmp(s, "</tool_response>", 16)) {
            continue;
        }

        if (draw && y > -lh && y < g_h && n) {
            char b[400];
            snprintf(b, sizeof b, "%.*s", n, s);
            font(FT_MONO);
            ui_draw_ellipsis(g_dc, x + 12, y, w - 24, b, C_SUBTEXT);
        }

        y += lh;
    }
    return y + 8;
}

static int layout_approval_card(int x, int y0, int w, int perm, int draw)
{
    char q[460];
    const char *s, *nl;
    int left = 12; /* lines of the detail */
    int y;

    snprintf(q, sizeof q, "Approve tool: %s", g_ask_label);
    y = flow(x + 16, y0 + 14, w - 32, q, (int)strlen(q), C_TEXT, FT_BOLD, draw);
    for (s = g_ask_detail; s && *s && left > 0; s = nl ? nl + 1 : NULL, left--) {
        int n = (nl = strchr(s, '\n')) ? (int)(nl - s) : (int)strlen(s);

        if (left == 12) {
            y += 6;
        }

        y = n ? flow(x + 16, y, w - 32, s, n > 600 ? 600 : n, C_SUBTEXT, FT_MONO, draw) : y + 8;
    }

    if (s && *s) {
        snprintf(q, sizeof q, "... (%d bytes total)", (int)strlen(g_ask_detail));

        if (draw) {
            text(FT_SM, x + 16, y + 2, q, mlen(q), C_OVERLAY1);
        }

        y += 20;
    }

    y += 12;

    if (draw) {
        int bx = x + 16;
        int perm_w;
        bx += button(bx, y, "Allow", 1, ID_ALLOW, 0) + 8;
        bx += button(bx, y, "Allow Category (Session)", 0, ID_ALLOWCHAT, 0) + 8;
        bx += button(bx, y, "Deny", 0, ID_DENY, 0) + 14;
        snprintf(q, sizeof q, "%s", k_ai_permissions[perm].name);

        perm_w = tw(FT_SM, q, mlen(q));
        if (bx + perm_w < x + w - 12) {
            text(FT_SM, x + w - 16 - perm_w, y + 9, q, mlen(q), C_OVERLAY0);
        }
    }

    return y + 30 + 14;
}

/* One tool message at y; returns the y below it. */
static int draw_tools(int i, int x, int y, int w, int draw)
{
    Msg *m = &g_msg[i];
    const char *s = m->note, *nl;
    int last = (i == g_nmsg - 1);
    x += 28;
    w -= 28;

    for (; s && *s; s = nl ? nl + 1 : NULL) {
        int n = (nl = strchr(s, '\n')) ? (int)(nl - s) : (int)strlen(s);

        if (draw && y > -LINE_H && y < g_h) {
            char b[400];
            snprintf(b, sizeof b, "%.*s", n, s);

            if (tool_line_failed(s)) {
                draw_icon_x(x, y, C_PEACH);
            } else {
                draw_icon_check(x, y, C_GREEN);
            }

            font(FT_UI);
            ui_draw_ellipsis(g_dc, x + 20, y, w - 80, b, C_SUBTEXT);

            if (!nl && m->len) {
                const char *sh = m->expanded ? "Hide" : "Show";
                int bw = tw(FT_UI, b, mlen(b));
                int bx;

                if (bw > w - 80) {
                    bw = w - 80;
                }

                bx = x + 32 + bw;
                text(FT_SM, bx, y + 2, sh, 4, hov(ID_TOGGLE_EXPAND, i) ? C_LAVENDER : C_MAUVE);
                hot(bx - 6, y - 2, bx + 36, y + 20, ID_TOGGLE_EXPAND, i);
            }
        }

        y += LINE_H + 2;
    }

    if (m->expanded && m->len) { /* exactly what the model got */
        int y0 = y + 4;
        int y1 = layout_tool_output(x, y0, w, m->text, 0);

        if (draw) {
            round_r(g_dc, x, y0, x + w, y1, 8, C_MANTLE, C_SURFACE0);
            layout_tool_output(x, y0, w, m->text, 1);
        }

        y = y1 + 6;
    }

    if (last && g_tool_busy) {
        char b[440];
        snprintf(b, sizeof b, "Working: %s", g_ask_label);

        if (draw) {
            font(FT_UI);
            ui_draw_ellipsis(g_dc, x + 20, y, w - 20, b, C_OVERLAY1);
        }

        y += LINE_H + 2;
    }

    if (last && g_approve) { /* the question to the user */
        int y0 = y + 4;
        int perm = (g_call[g_icall].tool < 0) ? 0 : k_tools[g_call[g_icall].tool].perm;
        int y1 = layout_approval_card(x, y0, w, perm, 0);

        if (draw) {
            round_r(g_dc, x, y0, x + w, y1, 10, C_MANTLE, C_MAUVE);
            hot(x, y0, x + w, y1, ID_NONE, 0);
            layout_approval_card(x, y0, w, perm, 1);
        }

        y = y1 + 6;
    }

    return y + 12;
}

static int layout_user_bubble_text(const char *s, int x, int y0, int text_w, int draw)
{
    int ty = y0 + 9;
    for (;;) {
        const char *nl = strchr(s, '\n');
        int len = nl ? (int)(nl - s) : (int)strlen(s);
        ty = flow(x, ty, text_w, s, len, C_TEXT, FT_UI, draw);

        if (!nl) {
            break;
        }

        s = nl + 1;
    }
    return ty + 7 - y0;
}

static int draw_user_bubble(const Msg *m, int x, int y, int w, int draw)
{
    int one = tw(FT_UI, m->text, m->len);
    int max_bw = w * 3 / 4;
    int bw = one + 28;
    int text_x, h;

    if (bw > max_bw || strchr(m->text, '\n')) {
        bw = max_bw;
    }

    text_x = x + w - bw + 14;
    h = layout_user_bubble_text(m->text, text_x, y, bw - 26, 0);

    if (draw) {
        round_fill(g_dc, x + w - bw, y, x + w, y + h, 10, C_SURFACE1);
        layout_user_bubble_text(m->text, text_x, y, bw - 26, 1);
    }

    return y + h + 18;
}

static int draw_think_block(const Msg *m, int msg_idx, int is_last, int tx, int y, int tw_,
                            const char *open_tag, const char *close_tag, int draw)
{
    const char *body = open_tag ? open_tag + 7 : m->text;
    int thinking = !close_tag;
    const char *lb = (thinking && is_last && g_busy) ? "Thinking..." : "Thinking";

    if (draw) {
        int on = hov(ID_TOGGLE_EXPAND, msg_idx);
        int lw = tw(FT_SM, lb, mlen(lb));
        const char *sh = m->expanded ? "Hide" : "Show";
        text(FT_SM, tx, y + 2, lb, mlen(lb), on ? C_TEXT : C_OVERLAY1);
        text(FT_SM, tx + lw + 10, y + 2, sh, 4, on ? C_LAVENDER : C_MAUVE);
        hot(tx, y - 2, tx + lw + 50, y + 20, ID_TOGGLE_EXPAND, msg_idx);
    }

    y += 26;

    if (m->expanded) {
        const char *s = body;
        const char *end = close_tag ? close_tag : m->text + m->len;
        int y0 = y;
        while (s < end) {
            const char *nl = (const char *)memchr(s, '\n', (size_t)(end - s));

            int n = (int)((nl ? nl : end) - s);
            if (n) {
                y = flow(tx + 14, y, tw_ - 14, s, n, C_OVERLAY1, FT_UI, draw);
            } else {
                y += 6;
            }

            if (!nl) {
                break;
            }

            s = nl + 1;
        }

        if (draw) {
            fill_r(g_dc, tx, y0, tx + 2, y, C_SURFACE1);
        }

        y += 10;
    }

    return y;
}

static int draw_assistant_body(const Msg *m, int msg_idx, int is_last, int tx, int y, int tw_,
                               const char *body, const char *open_tag, const char *call, int plain,
                               int draw)
{
    if (m->error) {
        const char *es = m->text;
        for (;;) {
            const char *nl = strchr(es, '\n');

            int en = nl ? (int)(nl - es) : (int)strlen(es);
            if (en) {
                COLORREF col = (es == m->text) ? C_PEACH : C_OVERLAY1;
                int f = (es == m->text) ? FT_UI : FT_MONO;
                y = flow(tx, y, tw_, es, en, col, f, draw);
            } else {
                y += 6;
            }

            if (!nl) {
                break;
            }

            es = nl + 1;
        }
    } else if (call && !plain) {
        char *say_buf = _strdup(body);
        if (say_buf) {
            int k = (int)(call - body);
            say_buf[k] = 0;
            while (k > 0 && say_buf[k - 1] <= ' ' && say_buf[k - 1] >= 0) {
                say_buf[--k] = 0;
            }
            y = rich(tx, y, tw_, say_buf, msg_idx, draw);
            free(say_buf);
        }
    } else if (*body && !call) {
        y = rich(tx, y, tw_, body, msg_idx, draw);
    }

    if (is_last && g_busy && !m->error && ((!*body && !open_tag) || call)) {
        const char *lb = call        ? "Choosing the next step..."
                         : g_loading ? "Loading the model. This takes a moment the first time..."
                                     : "...";

        if (draw) {
            text(FT_UI, tx, y, lb, mlen(lb), C_OVERLAY1);
        }

        y += LINE_H;
    }

    if (is_last && g_busy && !g_quick && g_show_stats && g_st.tokens) { /* while it is written */
        char b[120], a1[20], a2[20], a3[20];

        if (g_st.n_ctx) {
            snprintf(b, sizeof b, "%.1f tok/s, %s tokens   |   context %s of %s", g_st.write_tps,
                     thousands(g_st.tokens, a1), thousands(g_st.ctx, a2),
                     thousands(g_st.n_ctx, a3));
        } else {
            snprintf(b, sizeof b, "%.1f tok/s, %s tokens", g_st.write_tps,
                     thousands(g_st.tokens, a1));
        }

        if (draw) {
            text(FT_SM, tx, y + 9, b, mlen(b), C_OVERLAY0);
        }

        y += 28;
    }

    return y;
}

/* Drops trailing "   | ..." segments from a stats line until it fits within max_w. */
static int fit_stats_segments(const char *note, int max_w)
{
    int n = mlen(note);
    while (n > 8 && tw(FT_SM, note, n) > max_w) {
        n--;
        while (n > 8 && strncmp(note + n, "   |", 4) != 0) {
            n--;
        }
    }
    return n;
}

static int draw_msg_footer(const Msg *m, int msg_idx, int is_last, int tx, int y, int tw_,
                           const char *body, int draw)
{
    int bx = tx;
    int vis, on, cw;

    y += 6;
    vis = draw && y > -40 && y < g_h;

    if (!m->error && *body) {
        int copied = g_toast[0] && g_toast_id == ID_COPY && g_toast_arg == msg_idx;
        const char *cl = copied ? g_toast : "Copy";
        int cln = mlen(cl);
        on = hov(ID_COPY, msg_idx);
        cw = tw(FT_SM, cl, cln);

        if (vis) {
            text(FT_SM, bx, y + 3, cl, cln, copied ? C_GREEN : on ? C_TEXT : C_OVERLAY1);
            hot(bx - 4, y - 2, bx + cw + 4, y + 20, ID_COPY, msg_idx);
        }

        bx += cw + 16;
    }

    if (m->from[0] && !m->error) {
        if (vis) {
            text(FT_SM, bx, y + 3, m->from, mlen(m->from), C_OVERLAY0);
        }

        bx += tw(FT_SM, m->from, mlen(m->from)) + 16;
    }

    if (is_last && !m->error && !m->priv && !sicmp(g_mode, "ask") && sicmp(g_provider, "local") &&
        (!m->from[0] || !strcmp(m->from, "Local") || !strcmp(m->from, "On this PC"))) {
        char lb[64];
        snprintf(lb, sizeof lb, "Ask %s instead", ai_provider_name(g_provider));
        on = hov(ID_CLOUD, msg_idx);
        cw = tw(FT_SM, lb, mlen(lb));

        if (vis) {
            text(FT_SM, bx, y + 3, lb, mlen(lb), on ? C_LAVENDER : C_MAUVE);
            hot(bx - 4, y - 2, bx + cw + 4, y + 20, ID_CLOUD, msg_idx);
        }

        bx += cw + 16;
    } else if (m->error && vis) {
        on = hov(ID_SETTINGS, msg_idx);
        text(FT_SM, bx, y + 3, "Open Settings", 13, on ? C_LAVENDER : C_MAUVE);
        hot(bx - 4, y - 2, bx + tw(FT_SM, "Open Settings", 13) + 4, y + 20, ID_SETTINGS, msg_idx);
    }

    if (m->note && g_show_stats && !m->error) {
        int n = mlen(m->note);
        int nw = tw(FT_SM, m->note, n);

        int nx = tx + tw_ - nw;
        if (nx <= bx) { /* a line of its own, with as many of the numbers as fit */
            n = fit_stats_segments(m->note, tw_);
            y += 20;
            nx = tx;
        }

        if (vis) {
            text(FT_SM, nx, y + 3, m->note, n, C_OVERLAY0);
        }
    }

    return y + 22;
}

static int draw_msg(int i, int x, int y, int w, int draw)
{
    Msg *m = &g_msg[i];
    int last = (i == g_nmsg - 1);

    if (m->role == R_TOOL) {
        return g_quick ? y : draw_tools(i, x, y, w, draw);
    }

    if (m->role == R_USER) {
        return g_quick ? y : draw_user_bubble(m, x, y, w, draw);
    }

    const char *t = m->text;
    const char *o = strstr(t, "<think>");
    const char *e = strstr(t, "</think>");
    const char *call = calls_start(skip_think(t));
    int plain = 1; /* nothing but a tool call: its row comes next */

    if (call) {
        for (const char *p = skip_think(t); p < call; p++) {
            if (*p > ' ') {
                plain = 0;
            }
        }
    }

    if (call && plain && !o && !last) {
        return y;
    }

    if (!g_quick && draw && y > -40 && y < g_h) {
        spark(x + 7, y + 9, 7, C_MAUVE);
    }

    int tx = g_quick ? x : x + 28;
    int tw_ = g_quick ? w : w - 28;

    if ((o || e) && !m->error) {
        y = draw_think_block(m, i, last, tx, y, tw_, o, e, draw);
        t = skip_think(t);
    }

    y = draw_assistant_body(m, i, last, tx, y, tw_, t, o, call, plain, draw);

    if (call && !(last && g_busy)) {
        return y + 10; /* the steps follow */
    }

    if (!(last && g_busy) && !g_quick) {
        y = draw_msg_footer(m, i, last, tx, y, tw_, t, draw);
    }

    return y + 16;
}

static void draw_messages(int x, int top, int w, int bottom)
{
    int y = 0;
    for (int i = 0; i < g_nmsg; i++) {
        y = draw_msg(i, x, y, w, 0);
    }
    g_msg_sb.total = y;
    g_msg_sb.vis = bottom - top;

    int max = scroll_max(&g_msg_sb);
    if (g_stick || g_msg_sb.pos > max) {
        g_msg_sb.pos = max;
    }

    if (g_msg_sb.pos < 0) {
        g_msg_sb.pos = 0;
    }

    y = top - g_msg_sb.pos;
    for (int i = 0; i < g_nmsg; i++) {
        y = draw_msg(i, x, y, w, 1);
    }
}

static void draw_scrollbar(int x, int top, int bottom)
{
    scroll_clear_thumb(&g_msg_sb);

    if (g_msg_sb.total <= g_msg_sb.vis) {
        return;
    }

    RECT tr = {x, top, x + 10, bottom};
    ui_draw_scrollbar(g_dc, &tr, g_msg_sb.total, g_msg_sb.vis, g_msg_sb.pos, g_msg_sb.dragging,
                      &g_msg_sb.thumb);
}

/* The numbers behind the last answer, and what the model was told. */
static int det_row(int x, int y, int w, const char *name, const char *val, COLORREF c)
{
    int vw = tw(FT_BOLD, val, mlen(val)), room = w - tw(FT_UI, name, mlen(name)) - 12;

    if (y > -LINE_H && y < g_h) {
        text(FT_UI, x, y, name, mlen(name), C_SUBTEXT);
        font(FT_BOLD);
        ui_draw_ellipsis(g_dc, vw < room ? x + w - vw : x + w - room, y, room, val, c);
    }

    return y + LINE_H + 3;
}

static int det_head(int x, int y, const char *s)
{
    if (y + 8 > -LINE_H && y + 8 < g_h) {
        text(FT_BOLD, x, y + 8, s, mlen(s), C_LAVENDER);
    }

    return y + 36;
}

static COLORREF ctx_color(int used, int size)
{
    return size && used * 10LL > size * 9LL ? C_PEACH : C_MAUVE;
}

static const char *stop_reason_label(const char *stop)
{
    if (!strcmp(stop, "limit")) {
        return "Token limit";
    }

    if (!strcmp(stop, "context")) {
        return "Context full";
    }

    if (!strcmp(stop, "cancelled")) {
        return "Cancelled";
    }

    return "Complete";
}

static void draw_details(void)
{
    static const char *const no = "-";
    int x0 = g_w - DETAILS_W, x = x0 + 18, w = DETAILS_W - 42, top = HEAD_H;
    int y = top + 6 - g_det_sb.pos;
    int h = g_st.have || g_st.tokens;
    char b[160], a1[20], a2[20];
    const char *s, *nl;

    fill_r(g_dc, x0, 0, g_w, g_h, C_MANTLE);
    fill_r(g_dc, x0, 0, x0 + 1, g_h, C_SURFACE0);
    hot(x0, 0, g_w, g_h, ID_NONE, 1);

    y = det_head(x, y, "Generation");
    snprintf(b, sizeof b, "%.1f tok/s", g_st.write_tps);
    y = det_row(x, y, w, "Decode", h && g_st.write_tps > 0 ? b : no, C_TEXT);
    snprintf(b, sizeof b, "%.1f tok/s", g_st.read_tps);
    y = det_row(x, y, w, "Prefill", h && g_st.read_tps > 0 ? b : no, C_TEXT);
    snprintf(b, sizeof b, "%.2f s", (g_st.done ? g_st.first_ms : g_st.read_ms) / 1000.0);
    y = det_row(x, y, w, "TTFT", h ? b : no, C_TEXT);
    snprintf(b, sizeof b, "%.2f s", g_st.write_ms / 1000.0);
    y = det_row(x, y, w, "Decode Time", h ? b : no, C_TEXT);
    snprintf(b, sizeof b, "%s", thousands(g_st.prompt, a1));
    y = det_row(x, y, w, "Prompt Tokens", h ? b : no, C_TEXT);
    snprintf(b, sizeof b, "%s / %s", thousands(g_st.tokens, a1), thousands(g_max_tokens, a2));
    y = det_row(x, y, w, "Output Tokens", h ? b : no, C_TEXT);

    if (g_st.done) {
        s = stop_reason_label(g_st.stop);
        y = det_row(x, y, w, "Stop Reason", s, strcmp(s, "Complete") ? C_PEACH : C_TEXT);
    }

    y = det_head(x, y, "Context Window");

    if (g_st.n_ctx) {
        int bw = (int)((long long)w * g_st.ctx / g_st.n_ctx);
        snprintf(b, sizeof b, "%s / %s tok (%d%%)", thousands(g_st.ctx, a1),
                 thousands(g_st.n_ctx, a2), (int)(g_st.ctx * 100LL / g_st.n_ctx));

        if (y > -LINE_H && y < g_h) {
            text(FT_UI, x, y, b, mlen(b), C_TEXT);
        }

        if (y + 24 > -10 && y + 24 < g_h) {
            round_fill(g_dc, x, y + 24, x + w, y + 32, 4, C_SURFACE1);

            if (g_st.ctx) {
                round_fill(g_dc, x, y + 24, x + clamp_int(bw, 8, w), y + 32, 4,
                           ctx_color(g_st.ctx, g_st.n_ctx));
            }
        }

        y += 44;
    } else {
        const char *ctx_note =
            g_st.cloud ? "Not reported by cloud provider." : "Populated after first local reply.";
        y = flow(x, y, w, ctx_note, mlen(ctx_note), C_OVERLAY1, FT_UI, 1) + 4;
    }

    if (g_context) {
        snprintf(b, sizeof b, "%s tok", thousands(g_context, a1));
        y = det_row(x, y, w, "History Limit", b, C_TEXT);
    }

    if (g_st.dropped) {
        snprintf(b, sizeof b, "%d oldest", g_st.dropped);
        y = det_row(x, y, w, "Turns Dropped", b, C_PEACH);
    }

    y = det_head(x, y, "Model");

    s = g_st.model[0] ? g_st.model : g_model_sel >= 0 ? g_models[g_model_sel].name : "none";
    if (strrchr(s, '\\')) {
        s = strrchr(s, '\\') + 1;
    }

    y = flow(x, y, w, s, mlen(s), C_TEXT, FT_UI, 1) + 3;

    if (g_nmsg && g_msg[g_nmsg - 1].priv && sicmp(g_mode, "local")) {
        const char *taint_note = "Session privacy-tainted: forced to local inference.";
        y = flow(x, y, w, taint_note, mlen(taint_note), C_PEACH, FT_UI, 1) + 3;
    }

    if (g_st.done && (g_st.cloud || strcmp(g_st.stop, "cancelled"))) {
        const char *backend =
            g_st.cloud ? ai_provider_name(g_provider) : (g_st.gpu ? "Local GPU" : "Local CPU");
        y = det_row(x, y, w, "Backend", backend, C_TEXT);
    }

    y = det_row(x, y, w, "Temperature",
                g_temp[0]    ? g_temp
                : g_st.cloud ? "provider default"
                             : "0.0 (greedy)",
                C_TEXT);

    y = det_head(x, y, "System Prompt");
    {
        const char *ed = "Edit";
        int ew = tw(FT_UI, ed, 4);

        if (y - 28 >= top - 4 && y - 28 < g_h) {
            text(FT_UI, x + w - ew, y - 28, ed, 4, hov(ID_INSTR, 0) ? C_LAVENDER : C_MAUVE);
            hot(x + w - ew - 6, y - 32 < top ? top : y - 32, x + w + 6, y - 8, ID_INSTR, 0);
        }
    }
    for (s = g_sys; s && *s; s = nl ? nl + 1 : NULL) {
        int n = (nl = strchr(s, '\n')) ? (int)(nl - s) : (int)strlen(s);
        y = n ? flow(x, y, w, s, n, C_SUBTEXT, FT_UI, 1) : y + 8;
    }

    g_det_sb.total = (y + 20 + g_det_sb.pos) - top;

    g_det_sb.vis = g_h - top;
    if (g_det_sb.vis < 1) {
        g_det_sb.vis = 1;
    }

    scroll_clamp(&g_det_sb);

    scroll_clear_thumb(&g_det_sb);

    if (g_det_sb.total > g_det_sb.vis) {
        RECT tr = {g_w - 12, top + 4, g_w - 2, g_h - 6};
        ui_draw_scrollbar(g_dc, &tr, g_det_sb.total, g_det_sb.vis, g_det_sb.pos, g_det_sb.dragging,
                          &g_det_sb.thumb);
    }

    fill_r(g_dc, x0 + 1, 0, g_w, top, C_MANTLE);
    fill_r(g_dc, x0 + 1, top - 1, g_w, top, C_SURFACE0);
    hot(x0, 0, g_w, top, ID_NONE, 2);
    text(FT_BOLD, x, (top - g_fh[FT_BOLD]) / 2, "Details", 7, C_TEXT);
    {
        int cw = tw(FT_UI, "Close", 5) + 26;
        button(g_w - 14 - cw, (top - 30) / 2, "Close", 0, ID_DETAILS, 1);
    }
}

static void where_text(char *out, int cap)
{
    if (!sicmp(g_mode, "cloud") && !(g_nmsg && g_msg[g_nmsg - 1].priv)) {
        snprintf(out, (size_t)cap, "%s (Cloud)", ai_provider_name(g_provider));
    } else if (g_model_sel < 0) {
        scpy(out, "No local model", cap);
    } else {
        snprintf(out, (size_t)cap, "%s (Local)", g_models[g_model_sel].name);
    }
}

static void paint_quick(void)
{
    scroll_clear_thumb(&g_side_sb);
    scroll_clear_thumb(&g_det_sb);
    fill_r(g_dc, 0, 0, g_w, g_h, C_MANTLE);
    int bot = g_h - 58;
    draw_messages(24, 66, g_w - 48, bot);
    fill_r(g_dc, 0, 0, g_w, 58, C_MANTLE);
    fill_r(g_dc, 0, bot, g_w, g_h, C_MANTLE);
    frame_r(g_dc, 0, 0, g_w, g_h, RGB(0x4A, 0x4E, 0x6A));
    spark(29, 29, 8, C_MAUVE);
    font(FT_LG);

    if (g_nmsg) {
        char q[300];
        title_from(g_msg[0].text, q, sizeof q);
        ui_draw_ellipsis(g_dc, 54, (58 - g_fh[FT_LG]) / 2, g_w - 78, q, C_TEXT);
    }

    fill_r(g_dc, 1, 58, g_w - 1, 59, C_SURFACE0);
    fill_r(g_dc, 1, bot, g_w - 1, bot + 1, C_SURFACE0);
    draw_scrollbar(g_w - 14, 66, bot - 6);
    int x = 22, y = bot + 14;

    if (g_busy) {
        x += button(x, y, "Stop", 0, ID_STOP, 0) + 8;
    } else if (g_nmsg > 1 && !g_msg[1].error) {
        x += button(x, y, (g_toast[0] && g_toast_id == ID_COPY) ? g_toast : "Copy", 0, ID_COPY, 1) +
             8;
    } else if (g_nmsg > 1) {
        x += button(x, y, "Open Settings", 0, ID_SETTINGS, 0) + 8;
    }

    button(x, y, "Continue in chat", 1, ID_CONTINUE, 0);
    int ew = tw(FT_SM, "Esc", 3) + 12, cw = tw(FT_SM, "Close", 5);
    text(FT_SM, g_w - 22 - cw, y + (30 - g_fh[FT_SM]) / 2, "Close", 5, C_OVERLAY1);
    round_r(g_dc, g_w - 28 - cw - ew, y + 5, g_w - 28 - cw, y + 25, 5, C_SURFACE0, C_SURFACE1);
    text(FT_SM, g_w - 22 - cw - ew, y + (30 - g_fh[FT_SM]) / 2, "Esc", 3, C_SUBTEXT);
    hot(g_w - 30 - cw - ew, y, g_w - 16, y + 30, ID_CLOSE, 0);
}

static const char *const k_examples[] = {"Explain what a page fault is",
                                         "Write a batch file that backs up a folder",
                                         "Help me word a short email"};

static void paint_header(int rw)
{
    int max_right;
    fill_r(g_dc, SIDE_W, 0, g_w, HEAD_H, C_BASE);

    /* Right: context usage meter and Details toggle */
    {
        const char *lb = g_details ? "Hide details" : "Details";
        int bw = tw(FT_UI, lb, mlen(lb)) + 26, bx = rw - 20 - bw;
        max_right = bx - 12;
        button(bx, 13, lb, 0, ID_DETAILS, 0);

        if (g_st.n_ctx && g_show_stats && bx - SIDE_W > 420) {
            char b[80], a1[20], a2[20];
            int cw = (int)(60LL * g_st.ctx / g_st.n_ctx);
            snprintf(b, sizeof b, "Context %s of %s", thousands(g_st.ctx, a1),
                     thousands(g_st.n_ctx, a2));

            int cx = bx - 84 - tw(FT_SM, b, mlen(b));
            if (cx > SIDE_W + 180) {
                text(FT_SM, cx, 13 + (30 - g_fh[FT_SM]) / 2, b, mlen(b), C_OVERLAY1);
                round_fill(g_dc, bx - 74, 25, bx - 14, 31, 3, C_SURFACE1);

                if (g_st.ctx) {
                    round_fill(g_dc, bx - 74, 25, bx - 74 + clamp_int(cw, 6, 60), 31, 3,
                               ctx_color(g_st.ctx, g_st.n_ctx));
                }

                max_right = cx - 14;
            }
        }
    }

    /* Left: model picker trigger */
    {
        char wt[140];
        where_text(wt, sizeof wt);
        int pw = tw(FT_UI, wt, mlen(wt)) + 46;

        int max_pw = max_right - (SIDE_W + 20);
        if (max_pw < 80) {
            max_pw = 80;
        }

        if (pw > max_pw) {
            pw = max_pw;
        }

        round_fill(g_dc, SIDE_W + 20, 13, SIDE_W + 20 + pw, 43, 7,
                   hov(ID_PICKER, 0) || g_picker ? C_SURFACE1 : C_SURFACE0);
        font(FT_UI);
        ui_draw_ellipsis(g_dc, SIDE_W + 34, 13 + (30 - g_fh[FT_UI]) / 2, pw - 44, wt, C_TEXT);
        for (int i = 0; i < 4; i++) {
            fill_r(g_dc, SIDE_W + pw - 4 + i, 26 + i, SIDE_W + pw - 2 + i, 27 + i, C_SUBTEXT);
            fill_r(g_dc, SIDE_W + pw + 4 - i, 26 + i, SIDE_W + pw + 6 - i, 27 + i, C_SUBTEXT);
        }
        hot(SIDE_W + 20, 13, SIDE_W + 20 + pw, 43, ID_PICKER, 0);
    }
}

static void paint_empty_state(int x, int w)
{
    int cy = g_h / 2 - 110;
    const char *h = "What can I help with?";
    spark(x + w / 2, cy, 16, C_MAUVE);
    text(FT_LG, x + (w - tw(FT_LG, h, mlen(h))) / 2, cy + 32, h, mlen(h), C_TEXT);
    for (int i = 0; i < 3; i++) {
        const char *s = k_examples[i];
        int bw = tw(FT_UI, s, mlen(s)) + 26;
        int bx = x + (w - bw) / 2;
        int ey = cy + 78 + i * 38;
        round_r(g_dc, bx, ey, bx + bw, ey + 30, 7, hov(ID_EXAMPLE, i) ? C_SURFACE0 : C_BASE,
                C_SURFACE1);
        text(FT_UI, bx + 13, ey + (30 - g_fh[FT_UI]) / 2, s, mlen(s), C_SUBTEXT);
        hot(bx, ey, bx + bw, ey + 30, ID_EXAMPLE, i);
    }
}

static void paint_composer(int x, int w, int iy, int ih, int lines)
{
    round_r(g_dc, x - 8, iy, x + w + 8, iy + ih, 10, C_MANTLE, C_SURFACE1);
    hot(x - 8, iy, x + w + 8, iy + ih, ID_INPUT, 0);
    RECT mr = {x - 4, iy + (lines == 1 ? (ih - g_fh[FT_UI] - 16) / 2 : 5), x + w - 86, iy + ih - 5};

    if (lines == 1) {
        mr.bottom = mr.top + g_fh[FT_UI] + 16;
    }

    ui_memo_draw(g_dc, g_f[FT_UI], g_fh[FT_UI], &g_memo, &mr, 1, "Ask Petra");
    {
        const char *sl = busy() ? "Stop" : "Send";
        int sw = tw(FT_BOLD, sl, 4) + 26;

        if (busy()) {
            button(x + w - tw(FT_UI, sl, 4) - 26 - 1, iy + ih - 38, sl, 0, ID_STOP, 0);
        } else {
            button(x + w - sw - 1, iy + ih - 38, sl, 1, ID_SEND, 0);
        }
    }
}

static void paint_sidebar(void)
{
    fill_r(g_dc, 0, 0, SIDE_W, g_h, C_MANTLE);
    fill_r(g_dc, SIDE_W, 0, SIDE_W + 1, g_h, C_SURFACE0);
    g_side_sb.total = g_nchats * 36 + 12;

    g_side_sb.vis = g_h - 60;
    if (g_side_sb.vis < 1) {
        g_side_sb.vis = 1;
    }

    scroll_clamp(&g_side_sb);

    {
        int has_sb = g_side_sb.total > g_side_sb.vis;
        int sr = has_sb ? SIDE_W - 14 : SIDE_W - 10;
        int y = 60 - g_side_sb.pos;
        for (int i = 0; i < g_nchats; i++, y += 36) {
            if (y < 24 || y > g_h) {
                continue;
            }

            int on = hov(ID_CHAT, i) || hov(ID_DELETE, i);

            int act = (i == g_cur);
            if (act || on) {
                round_fill(g_dc, 10, y, sr, y + 32, 7, act ? C_SURFACE1 : C_SURFACE0);
            }

            font(act ? FT_BOLD : FT_UI);
            ui_draw_ellipsis(g_dc, 22, y + (32 - g_fh[FT_UI]) / 2, sr - 34 - (on ? 22 : 0),
                             g_chats[i].title, act ? C_TEXT : C_SUBTEXT);
            hot(10, y, sr, y + 32, ID_CHAT, i);

            if (on) {
                COLORREF c = hov(ID_DELETE, i) ? C_RED : C_OVERLAY1;
                for (int k = 0; k < 9; k++) {
                    fill_r(g_dc, sr - 22 + k, y + 12 + k, sr - 20 + k, y + 13 + k, c);
                    fill_r(g_dc, sr - 13 - k, y + 12 + k, sr - 11 - k, y + 13 + k, c);
                }
                hot(sr - 30, y, sr, y + 32, ID_DELETE, i);
            }
        }
        scroll_clear_thumb(&g_side_sb);

        if (has_sb) {
            RECT tr = {SIDE_W - 11, 58, SIDE_W - 2, g_h - 6};
            ui_draw_scrollbar(g_dc, &tr, g_side_sb.total, g_side_sb.vis, g_side_sb.pos,
                              g_side_sb.dragging, &g_side_sb.thumb);
        }
    }

    fill_r(g_dc, 0, 0, SIDE_W, 54, C_MANTLE);
    hot(0, 0, SIDE_W, 54, ID_NONE, 3);
    button(12, 13, "New chat", 0, ID_NEW, 0);
}

static void paint_model_picker(void)
{
    int n = g_nmodels;
    int cloud = sicmp(g_provider, "local") != 0 && g_provider[0] != 0;
    int priv = g_nmsg && g_msg[g_nmsg - 1].priv;
    int cloud_active = !sicmp(g_mode, "cloud") && !priv;
    int px = SIDE_W + 20, py = 48;
    int pwid = clamp_int(420, 200, g_w - px - 12 < 200 ? 200 : g_w - px - 12);
    int list_h = (n + cloud) ? (n + cloud) * 34 : 26;
    int max_list_h = g_h - py - 12 - 12 - 44;
    int vis_list_h, ph, list_top, list_bot, sb_w;

    if (max_list_h < 34) {
        max_list_h = 34;
    }

    vis_list_h = list_h > max_list_h ? max_list_h : list_h;
    g_pick_max_scroll = list_h > vis_list_h ? list_h - vis_list_h : 0;
    g_pick_scroll = clamp_int(g_pick_scroll, 0, g_pick_max_scroll);

    ph = 12 + vis_list_h + 44;
    list_top = py + 6;
    list_bot = list_top + vis_list_h;
    sb_w = g_pick_max_scroll > 0 ? 12 : 0;
    g_pick_rect.left = px;
    g_pick_rect.top = py;
    g_pick_rect.right = px + pwid;
    g_pick_rect.bottom = py + ph;

    round_r(g_dc, px, py, px + pwid, py + ph, 9, C_MANTLE, C_SURFACE2);
    hot(px, py, px + pwid, py + ph, ID_NONE, 0);
    {
        int saved = SaveDC(g_dc);
        int y = list_top - g_pick_scroll;
        IntersectClipRect(g_dc, px + 2, list_top, px + pwid - 2 - sb_w, list_bot);

        if (!n && !cloud) {
            const char *empty_hint = "Put a .gguf model into C:\\models";
            text(FT_UI, px + 16, y + 6, empty_hint, mlen(empty_hint), C_SUBTEXT);
            y += 26;
        }

        for (int i = 0; i < n + cloud; i++, y += 34) {
            int is_cloud = (i == n);
            int sel = is_cloud ? cloud_active : (!cloud_active && i == g_model_sel);
            int disabled = is_cloud && priv;
            int no_creds = is_cloud && !priv && !g_cloud_ready;
            int hid = no_creds ? ID_SETTINGS : ID_MODEL;
            int harg = no_creds ? PICK_CLOUD_SETUP : i;
            int hy0 = y < list_top ? list_top : y;
            int hy1 = y + 32 > list_bot ? list_bot : y + 32;
            char r[40], nm[100];

            if (is_cloud) {
                snprintf(nm, sizeof nm, "%s", ai_provider_name(g_provider));
            } else {
                snprintf(nm, sizeof nm, "%s", g_models[i].name);
            }

            if (disabled) {
                scpy(r, "Cloud (blocked: tainted)", sizeof r);
            } else if (no_creds) {
                scpy(r, sicmp(g_provider, "http") == 0 ? "(no endpoint)" : "(no API key)",
                     sizeof r);
            } else if (is_cloud) {
                scpy(r, "Cloud", sizeof r);
            } else if (!g_models[i].mb) {
                r[0] = 0;
            } else if (g_models[i].mb < 1024) {
                snprintf(r, sizeof r, "%d MB", g_models[i].mb);
            } else {
                snprintf(r, sizeof r, "%d.%d GB", g_models[i].mb / 1024,
                         g_models[i].mb % 1024 * 10 / 1024);
            }

            if (!disabled && hov(hid, harg)) {
                round_fill(g_dc, px + 6, y, px + pwid - 6 - sb_w, y + 32, 6, C_SURFACE0);
            }

            if (sel) {
                round_fill(g_dc, px + 15, y + 12, px + 23, y + 20, 4, C_MAUVE);
            }

            int rw_ = tw(FT_SM, r, mlen(r));
            text(FT_SM, px + pwid - 18 - sb_w - rw_, y + (32 - g_fh[FT_SM]) / 2, r, mlen(r),
                 disabled || no_creds ? C_PEACH : C_OVERLAY1);
            font(sel ? FT_BOLD : FT_UI);
            ui_draw_ellipsis(g_dc, px + 34, y + (32 - g_fh[FT_UI]) / 2, pwid - 70 - sb_w - rw_, nm,
                             disabled   ? C_OVERLAY0
                             : no_creds ? C_SUBTEXT
                                        : C_TEXT);

            if (!disabled && hy1 > hy0) {
                hot(px + 6, hy0, px + pwid - 6 - sb_w, hy1, hid, harg);
            }
        }
        RestoreDC(g_dc, saved);
    }

    if (g_pick_max_scroll > 0) {
        RECT tr = {px + pwid - 11, list_top + 2, px + pwid - 2, list_bot - 2};
        ui_draw_scrollbar(g_dc, &tr, list_h, vis_list_h, g_pick_scroll, 0, NULL);
    }

    fill_r(g_dc, px + 1, list_bot + 4, px + pwid - 1, list_bot + 5, C_SURFACE0);
    text(FT_UI, px + 16, list_bot + 13, "AI settings", 11,
         hov(ID_SETTINGS, PICK_SETTINGS_LINK) ? C_LAVENDER : C_MAUVE);
    hot(px + 6, list_bot + 6, px + pwid - 6, list_bot + 38, ID_SETTINGS, PICK_SETTINGS_LINK);
}

static void paint_full(void)
{
    int rw = (g_details && g_w - SIDE_W - DETAILS_W > 360)
                 ? (g_w - DETAILS_W)
                 : g_w; /* small windows: the panel lies on top */
    int x = SIDE_W + 30, w = rw - x - 30;

    if (w > 760) {
        x += (w - 760) / 2;
        w = 760;
    }

    fill_r(g_dc, 0, 0, g_w, g_h, C_BASE);

    font(FT_UI);
    g_memo.dc = g_dc;
    ui_memo_layout(&g_memo, w - 82 - 26);
    int lines = g_memo.nlines > 6 ? 6 : g_memo.nlines;

    int ih = lines * (g_fh[FT_UI] + 4) + 22;
    if (ih < 46) {
        ih = 46;
    }

    int iy = g_h - 20 - ih;

    if (g_nmsg) {
        draw_messages(x, HEAD_H + 14, w, iy - 12);
    } else {
        g_msg_sb.total = g_msg_sb.vis = 0;
    }

    fill_r(g_dc, SIDE_W, iy - 12, g_w, g_h, C_BASE);
    paint_header(rw);

    if (!g_nmsg) {
        paint_empty_state(x, w);
    }

    paint_composer(x, w, iy, ih, lines);
    draw_scrollbar(rw - 14, HEAD_H, iy - 14);
    paint_sidebar();

    if (g_details) {
        draw_details();
    } else {
        scroll_clear_thumb(&g_det_sb);
    }

    if (g_picker) {
        paint_model_picker();
    }
}

static void paint(HDC dst)
{
    if (!g_dc || g_bw != g_w || g_bh != g_h) {
        if (!g_dc) {
            g_dc = CreateCompatibleDC(dst);
            SetBkMode(g_dc, TRANSPARENT);
        }

        HBITMAP b = CreateCompatibleBitmap(dst, g_w, g_h);
        if (!g_dc || !b) {
            return;
        }

        SelectObject(g_dc, b);

        if (g_bmp) {
            DeleteObject(g_bmp);
        }

        g_bmp = b;
        g_bw = g_w;
        g_bh = g_h;
    }

    EnterCriticalSection(&g_cs);
    g_nhot = 0;

    if (g_quick) {
        paint_quick();
    } else {
        paint_full();
    }

    LeaveCriticalSection(&g_cs);
    BitBlt(dst, 0, 0, g_w, g_h, g_dc, 0, 0, SRCCOPY);
}

/* ----------------------------------------------------------- actions */

static void redraw(void) { InvalidateRect(g_hwnd, NULL, FALSE); }

static int hit(int x, int y)
{
    for (int i = g_nhot - 1; i >= 0; i--) {
        if (pt_in(&g_hot[i].r, x, y)) {
            return i;
        }
    }
    return -1;
}

static void open_settings(const char *page)
{
    char cmd[80];
    snprintf(cmd, sizeof cmd, "C:\\PetraOS\\system\\settings.exe %s", page);
    start_program(cmd, NULL);
}

static void set_toast(const char *msg, int id, int arg)
{
    scpy(g_toast, msg, sizeof g_toast);
    g_toast_id = id;
    g_toast_arg = arg;

    if (g_hwnd) {
        SetTimer(g_hwnd, TIMER_TOAST, 1500, NULL);
    }
}

static void copy_msg(int i)
{
    if (i < 0 || i >= g_nmsg) {
        return;
    }

    const char *t = skip_think(g_msg[i].text), *c = calls_start(t);
    if (ui_clip_set(g_hwnd, t, c ? (int)(c - t) : (int)strlen(t))) {
        set_toast("Copied", ID_COPY, i);
    }
}

static void choose_model(int i)
{
    static AiCfgText t;

    if (i >= g_nmodels) {
        if (g_nmsg && g_msg[g_nmsg - 1].priv) {
            return;
        }

        if (!g_cloud_ready) {
            open_settings("--ai");
            return;
        }
    }

    ai_cfg_read(&t);

    if (i < g_nmodels) {
        ai_cfg_set(&t, "local_model", g_models[i].path);

        if (!sicmp(g_mode, "cloud")) {
            ai_cfg_set(&t, "mode", "ask"); /* the cloud stays one click away */
        }
    } else {
        ai_cfg_set(&t, "mode", "cloud");
        ai_cfg_set(&t, "local_only", "0");
    }

    ai_cfg_write(&t);
    load_status();
}

static void make_window(int quick);

static void act(int id, int arg)
{
    if (id != ID_PICKER && id != ID_NONE) {
        g_picker = 0;
    }

    switch (id) {
    case ID_NEW:
        msgs_clear();
        g_cur = -1;
        g_outside = 0;
        g_granted = 0;
        break;
    case ID_CHAT:
        if (arg != g_cur) {
            open_chat(arg);
            g_outside = 0;
            g_granted = 0;
        }

        break;
    case ID_DELETE: {
        char path[320];

        if (arg < 0 || arg >= g_nchats) {
            break;
        }

        chat_path(g_chats[arg].file, path, sizeof path);

        if (MessageBoxA(g_hwnd, "Delete this conversation? It cannot be brought back.", "Petra AI",
                        MB_YESNO | MB_ICONWARNING) != IDYES) {
            break;
        }

        DeleteFileA(path);

        if (arg == g_cur) {
            msgs_clear();
            g_cur = -1;
            g_outside = 0;
            g_granted = 0;
        }

        load_chats();
        g_cur = -1;
        for (int i = 0; i < g_nchats; i++) {
            if (!strcmp(g_chats[i].file, g_file)) {
                g_cur = i;
            }
        }
        break;
    }
    case ID_PICKER:
        g_picker = !g_picker;
        g_pick_scroll = 0;

        if (g_picker) {
            load_status();
        }

        break;
    case ID_MODEL: choose_model(arg); break;
    case ID_SEND:
        if (busy()) {
            break;
        }

        g_outside = 0;
        send_text(g_in);
        ui_memo_set(&g_memo, g_in, INPUT_CAP, "");
        break;
    case ID_STOP: stop_all(); break;
    case ID_ALLOW: answer_call(1); break;
    case ID_ALLOWCHAT: answer_call(2); break;
    case ID_DENY: answer_call(0); break;
    case ID_DETAILS:
        g_details = !g_details;
        g_det_sb.pos = 0;
        load_status();
        break;
    case ID_INSTR: open_settings("--prompts"); break;
    case ID_COPY: copy_msg(arg); break;
    case ID_COPYCODE: {
        int msg_idx = CODE_ID_MSG(arg);
        int block_idx = CODE_ID_IDX(arg);
        int len = 0;

        const char *c = (msg_idx >= 0 && msg_idx < g_nmsg)
                            ? code_block(skip_think(g_msg[msg_idx].text), block_idx, &len)
                            : NULL;
        if (c && ui_clip_set(g_hwnd, c, len)) {
            set_toast("Copied", ID_COPYCODE, arg);
        }

        break;
    }
    case ID_TOGGLE_EXPAND:
        g_msg[arg].expanded = !g_msg[arg].expanded;
        g_stick = 0;
        break;
    case ID_CLOUD:
        if (busy() || g_nmsg < 2) {
            break;
        }

        EnterCriticalSection(&g_cs);
        while (g_nmsg > 1 && g_msg[g_nmsg - 1].role != R_USER) {
            msg_free(&g_msg[--g_nmsg]);
        }
        LeaveCriticalSection(&g_cs);
        g_step = 0;
        ask(1);
        break;
    case ID_SETTINGS: open_settings("--ai"); break;
    case ID_EXAMPLE:
        g_outside = 0;
        send_text(k_examples[arg]);
        break;
    case ID_CONTINUE: {
        HWND old = g_hwnd;
        g_outside = 0;
        save_chat();
        make_window(0);
        DestroyWindow(old);
        load_status();

        if (g_open && !g_busy) {
            PostMessageA(g_hwnd, WM_ANSWER, 1, (LPARAM)g_ticket); /* it went to the old window */
        }

        break;
    }
    case ID_CLOSE: DestroyWindow(g_hwnd); return;
    }
    redraw();
}

static void on_key(WPARAM vk)
{
    int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

    switch (vk) {
    case VK_ESCAPE:
        if (g_picker) {
            g_picker = 0;
            redraw();
        } else if (g_details) {
            g_details = 0;
            redraw();
        } else if (g_quick) {
            DestroyWindow(g_hwnd);
        } else if (busy()) {
            act(ID_STOP, 0);
        }

        return;

    case VK_PRIOR:
    case VK_NEXT:
        g_msg_sb.pos += (vk == VK_PRIOR) ? (-g_msg_sb.vis + 40) : (g_msg_sb.vis - 40);
        g_stick = (g_msg_sb.pos + g_msg_sb.vis >= g_msg_sb.total);
        redraw();
        return;

    case VK_UP:
    case VK_DOWN:
        if (g_quick) {
            g_msg_sb.pos += (vk == VK_UP) ? -40 : 40;
            g_stick = (g_msg_sb.pos + g_msg_sb.vis >= g_msg_sb.total);
            redraw();
            return;
        }

        break;

    case VK_RETURN:
        if (g_quick) {
            act(ID_CONTINUE, 0);
            return;
        }

        if (!shift) {
            act(ID_SEND, 0);
            return;
        }

        ui_memo_insert(&g_memo, "\n", 1);
        redraw();
        return;

    case 'C':
        if (g_quick) {
            if (ctrl) {
                act(ID_COPY, 1);
            }

            return;
        }

        break;

    case 'N':
        if (!g_quick && ctrl) {
            act(ID_NEW, 0);
            return;
        }

        break;
    }

    if (g_quick) {
        return;
    }

    if (!ui_memo_key(&g_memo, g_hwnd, vk)) {
        return;
    }

    redraw();
}

static LRESULT CALLBACK wndproc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    if (hw != g_hwnd && g_hwnd && msg != WM_NCCREATE && msg != WM_CREATE) {
        return DefWindowProcA(hw, msg, wp, lp);
    }

    switch (msg) {
    case WM_NCCALCSIZE:
        if (g_quick) {
            return 0; /* no title bar; the shadow and the round corners stay */
        }

        break;
    case WM_SIZE:
        g_w = LOWORD(lp);
        g_h = HIWORD(lp);
        redraw();
        return 0;
    case WM_GETMINMAXINFO:
        if (!g_quick) {
            ((MINMAXINFO *)lp)->ptMinTrackSize.x = 640;
            ((MINMAXINFO *)lp)->ptMinTrackSize.y = 420;
        }

        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hw, &ps);

        if (g_w > 0 && g_h > 0) {
            paint(dc);
        }

        EndPaint(hw, &ps);
        return 0;
    }
    case WM_ANSWER:
        if (wp && (LONG)lp == g_ticket) {
            save_chat();

            if (!g_quick) {
                load_status();
            }

            answer_ended();
        }

        redraw();
        return 0;
    case WM_TOOL:
        InterlockedExchange(&g_tool_busy, 0);

        if ((LONG)lp != g_ticket || !g_ncall) { /* the user went to another conversation */
            calls_free(g_call, g_ncall);
            g_ncall = 0;
        } else {
            if (g_tool_out.priv || (g_self_priv && g_self_priv(NULL, NULL, 0))) {
                g_msg[g_nmsg - 1].priv = 1;
            }

            if (g_tool_out.bad) {
                char d[380];
                tool_describe(&g_call[g_icall], d, sizeof d, NULL);
                snprintf(g_label, sizeof g_label, g_tool_stop ? "Stopped: %s" : "Did not work: %s",
                         d);
            }

            call_done(g_tool_out.s ? g_tool_out.s : "(nothing)", g_label);
            g_icall++;

            if (g_tool_stop) {
                calls_free(g_call, g_ncall);
                g_ncall = 0;
                save_chat();
            } else {
                next_call();
            }
        }

        redraw();
        return 0;
    case WM_TIMER:
        if (wp == TIMER_TOAST) {
            KillTimer(hw, TIMER_TOAST);
            g_toast[0] = 0;
            g_toast_id = 0;
            g_toast_arg = -1;
            redraw();
        }

        return 0;
    case WM_MOUSEMOVE: {
        g_mx = (short)LOWORD(lp);

        g_my = (short)HIWORD(lp);
        if (ui_memo_move(&g_memo, g_mx, g_my)) {
            redraw();
            return 0;
        }

        if (g_det_sb.dragging) {
            scroll_drag_to(&g_det_sb, g_h - HEAD_H - 10, g_my);
            redraw();
            return 0;
        }

        if (g_side_sb.dragging) {
            scroll_drag_to(&g_side_sb, g_h - 64, g_my);
            redraw();
            return 0;
        }

        if (g_msg_sb.dragging) {
            scroll_drag_to(&g_msg_sb, g_msg_sb.vis, g_my);
            g_stick = (g_msg_sb.pos + g_msg_sb.vis >= g_msg_sb.total);
            redraw();
            return 0;
        }

        int h = hit(g_mx, g_my), id = h < 0 ? 0 : g_hot[h].id, arg = h < 0 ? -1 : g_hot[h].arg;

        if (id != g_hov_id || arg != g_hov_arg) {
            g_hov_id = id;
            g_hov_arg = arg;
            redraw();
        }

        return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp), h;
        if (!g_quick && g_details && g_det_sb.thumb.bottom > g_det_sb.thumb.top &&
            x >= g_det_sb.thumb.left - 6 && y >= g_det_sb.thumb.top && y < g_det_sb.thumb.bottom) {
            scroll_begin_drag(&g_det_sb, hw, y);
            return 0;
        }

        if (!g_quick && g_side_sb.thumb.bottom > g_side_sb.thumb.top &&
            x >= g_side_sb.thumb.left - 6 && x < SIDE_W && y >= g_side_sb.thumb.top &&
            y < g_side_sb.thumb.bottom) {
            scroll_begin_drag(&g_side_sb, hw, y);
            return 0;
        }

        if (g_msg_sb.thumb.bottom > g_msg_sb.thumb.top && !(g_details && x >= g_w - DETAILS_W) &&
            x >= g_msg_sb.thumb.left - 6 && x <= g_msg_sb.thumb.right + 4 &&
            y >= g_msg_sb.thumb.top && y < g_msg_sb.thumb.bottom) {
            scroll_begin_drag(&g_msg_sb, hw, y);
            return 0;
        }

        h = hit(x, y);
        if (!g_quick && g_details && g_w - SIDE_W - DETAILS_W <= 360 && x < g_w - DETAILS_W &&
            (h < 0 || g_hot[h].id != ID_DETAILS)) {
            g_details = 0;

            if (h < 0) {
                redraw();
                return 0;
            }
        }

        if (h >= 0 && g_hot[h].id == ID_INPUT) {
            g_picker = 0;
            ui_memo_down(&g_memo, hw, x, y);
            redraw();
        } else if (h >= 0) {
            act(g_hot[h].id, g_hot[h].arg);
        } else if (g_picker) {
            g_picker = 0;
            redraw();
        }

        return 0;
    }
    case WM_LBUTTONUP:
        if (g_det_sb.dragging) {
            g_det_sb.dragging = 0;
            ReleaseCapture();
            redraw();
        } else if (g_side_sb.dragging) {
            g_side_sb.dragging = 0;
            ReleaseCapture();
            redraw();
        } else if (g_msg_sb.dragging) {
            g_msg_sb.dragging = 0;
            ReleaseCapture();
            redraw();
        } else if (ui_memo_up(&g_memo)) {
            redraw();
        }

        return 0;
    case WM_MOUSEWHEEL: {
        int d = (short)HIWORD(wp) / 120;

        if (!g_quick && g_picker && pt_in(&g_pick_rect, g_mx, g_my)) {
            g_pick_scroll = clamp_int(g_pick_scroll - d * 34, 0, g_pick_max_scroll);
        } else if (!g_quick && g_mx < SIDE_W) {
            g_side_sb.pos -= d * 72;
            scroll_clamp(&g_side_sb);
        } else if (!g_quick && g_details && g_mx >= g_w - DETAILS_W) {
            g_det_sb.pos -= d * 66;
            scroll_clamp(&g_det_sb);
        } else if (!g_quick && pt_in(&g_memo.r, g_mx, g_my) && g_memo.nlines > g_memo.vis) {
            ui_memo_wheel(&g_memo, d * 2);
        } else {
            g_msg_sb.pos -= d * 66;
            g_stick = (g_msg_sb.pos + g_msg_sb.vis >= g_msg_sb.total);
        }

        redraw();
        return 0;
    }
    case WM_CHAR:
        if (!g_quick && ui_memo_char(&g_memo, wp)) {
            redraw();
        }

        return 0;
    case WM_KEYDOWN: on_key(wp); return 0;
    case WM_DESTROY:
        stop_all();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hw, msg, wp, lp);
}

static void make_window(int quick)
{
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    HWND hw;
    g_quick = quick;
    g_hov_id = 0;
    g_msg_sb.pos = 0;
    g_stick = 1;
    g_hwnd = NULL;

    if (quick) { /* where the palette was */
        int w = 600, h = 420;
        hw = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, "PetraChat", "Petra AI",
                             WS_POPUP | WS_CAPTION | WS_VISIBLE, (sw - w) / 2, (sh - 36) / 6, w, h,
                             NULL, NULL, GetModuleHandleA(NULL), NULL);
    } else {
        RECT r = {0, 0, 1040, 700};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        hw = CreateWindowExA(0, "PetraChat", "Petra AI", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL,
                             NULL, GetModuleHandleA(NULL), NULL);
    }

    g_hwnd = hw;

    if (!hw) {
        ExitProcess(1);
    }

    RECT c;
    GetClientRect(hw, &c);
    g_w = c.right;
    g_h = c.bottom;
    SetForegroundWindow(hw);
    SetFocus(hw);
    redraw();
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show)
{
    static const struct {
        int px, bold, mono;
    } k_fonts[FT_COUNT] = {{14, 0, 0}, {14, 1, 0}, {11, 0, 0}, {20, 0, 0}, {14, 0, 1}};
    char arg[1024], quick[1024] = "";
    const char *p = GetCommandLineA();
    int is_quick = 0;
    (void)prev;
    (void)cmdline;
    (void)show;
    next_arg(&p, arg, sizeof arg);
    while (next_arg(&p, arg, sizeof arg)) {
        int q = !strcmp(arg, "--quick");
        if (q || !strcmp(arg, "--ask")) {
            g_outside = next_arg(&p, quick, sizeof quick) && quick[0];
            is_quick = q && g_outside;
        }
    }

    InitializeCriticalSection(&g_cs);
    tools_init();
    ui_memo_set(&g_memo, g_in, INPUT_CAP, "");
    for (int i = 0; i < FT_COUNT; i++) {
        g_f[i] = k_fonts[i].mono ? ui_font_mono(k_fonts[i].px, 0)
                                 : ui_font_ui(k_fonts[i].px, k_fonts[i].bold);
    }
    HDC dc = GetDC(NULL);
    for (int i = 0; i < FT_COUNT; i++) {
        SelectObject(dc, g_f[i]);
        g_fh[i] = ui_font_h(dc, 16);
    }
    ReleaseDC(NULL, dc);

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "PetraChat";
    RegisterClassExA(&wc);

    load_chats();
    make_window(is_quick);
    load_status();

    if (g_outside) {
        send_text(quick);
    }

    redraw();

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}

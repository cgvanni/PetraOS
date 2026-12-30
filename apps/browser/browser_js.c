/* browser_js.c - QuickJS-NG JavaScript + compact DOM/Web API bridge for PetraOS browser. */
#define _CRT_SECURE_NO_WARNINGS

#include "browser_js.h"

#ifndef PETRA_HAVE_QUICKJS

int bjs_available(void) { return 0; }
BrowserJs *bjs_create_and_run(const char *u, const char *h, size_t l, const BjsLoadOpts *o)
{
    (void)u;
    (void)h;
    (void)l;
    (void)o;
    return NULL;
}
void bjs_destroy(BrowserJs *js) { (void)js; }
int bjs_is_dirty(const BrowserJs *js)
{
    (void)js;
    return 0;
}
char *bjs_serialize_html(BrowserJs *js, size_t *out_len)
{
    (void)js;

    if (out_len) {
        *out_len = 0;
    }

    return NULL;
}
int bjs_dispatch_click(BrowserJs *js, const char *e, const char *b, const char *oc)
{
    (void)js;
    (void)e;
    (void)b;
    (void)oc;
    return 0;
}
int bjs_tick_timers(BrowserJs *js)
{
    (void)js;
    return 0;
}
int bjs_take_navigation(BrowserJs *js, char *out_url, size_t cap)
{
    (void)js;

    if (out_url && cap > 0) {
        out_url[0] = '\0';
    }

    return 0;
}
const char *bjs_title(const BrowserJs *js)
{
    (void)js;
    return "";
}
const char *bjs_console_log(const BrowserJs *js)
{
    (void)js;
    return "";
}
int bjs_script_count(const BrowserJs *js)
{
    (void)js;
    return 0;
}
int bjs_error_count(const BrowserJs *js)
{
    (void)js;
    return 0;
}

#else /* PETRA_HAVE_QUICKJS */

#include "browser_net.h"
#include <winhttp.h>
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif
#include "quickjs.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>

#define BJS_MEM_LIMIT        (32 * 1024 * 1024)
#define BJS_STACK_LIMIT      (384 * 1024)
#define BJS_MAX_CONSOLE      (32 * 1024)
#define BJS_MAX_NODES        65536
#define BJS_MAX_EXT_SCRIPTS  16
#define BJS_MAX_SCRIPT_SIZE  (512 * 1024)
#define BJS_EXT_TIMEOUT_MS   4000.0
#define BJS_FETCH_TIMEOUT_MS 5000.0
#define BJS_MAX_HTML_OUT     (8 * 1024 * 1024)

/* ============================================================================
 * Compact in-memory HTML DOM & Runtime State
 * ============================================================================ */

typedef enum JsNodeType {
    JSN_ELEMENT = 1,
    JSN_TEXT = 3,
    JSN_COMMENT = 8,
    JSN_DOCUMENT = 9,
    JSN_FRAGMENT = 11
} JsNodeType;

typedef struct JsAttr {
    char *name, *value;
} JsAttr;

typedef struct JsNode {
    int nid, attr_count, attr_cap, has_listener;
    JsNodeType type;
    char *tag, *text;
    JsAttr *attrs;
    struct JsNode *parent, *first_child, *last_child, *prev_sibling, *next_sibling;
} JsNode;

struct BrowserJs {
    JSRuntime *rt;
    JSContext *ctx;
    JsNode *doc, **nodes, *current_script, *write_after;
    int nodes_cap, next_nid, has_doctype, dirty, script_count, error_count, interrupted, has_nav;
    char page_url[BNET_MAX_URL], origin[320], nav_url[BNET_MAX_URL];
    char title[512], cookie[4096], ca_path_buf[512], insecure_origin_buf[300];
    BjsLoadOpts opts;
    char *console_buf;
    size_t console_len, console_cap;
    LARGE_INTEGER qpc_freq;
    double start_ms, script_deadline_ms, page_deadline_ms;
};

/* Per-origin in-memory localStorage (bounded, persists across navigations in-process) */
#define BJS_LS_MAX_ORIGINS   16
#define BJS_LS_MAX_ITEMS     64
#define BJS_LS_MAX_VAL       4096

typedef struct BjsLsItem {
    char *key;
    char *val;
} BjsLsItem;
typedef struct BjsLsOrigin {
    char origin[320];
    BjsLsItem items[BJS_LS_MAX_ITEMS];
    int count;
} BjsLsOrigin;

static BjsLsOrigin g_ls_origins[BJS_LS_MAX_ORIGINS];
static int g_ls_origin_count = 0;

static BjsLsOrigin *bjs_ls_get_origin(const char *origin, int create)
{
    int i;

    if (!origin || !origin[0]) {
        origin = "null";
    }

    for (i = 0; i < g_ls_origin_count; i++) {
        if (strcmp(g_ls_origins[i].origin, origin) == 0) {
            return &g_ls_origins[i];
        }
    }

    if (!create || g_ls_origin_count >= BJS_LS_MAX_ORIGINS) {
        return NULL;
    }

    BjsLsOrigin *o = &g_ls_origins[g_ls_origin_count++];
    memset(o, 0, sizeof(*o));
    snprintf(o->origin, sizeof(o->origin), "%s", origin);
    return o;
}

/* ============================================================================
 * Utilities & DOM Tree Operations
 * ============================================================================ */

static char *bjs_strdup(const char *s)
{
    size_t n;
    char *p;

    if (!s) {
        s = "";
    }

    n = strlen(s);

    p = (char *)malloc(n + 1);
    if (p) {
        memcpy(p, s, n + 1);
    }

    return p;
}

static char *bjs_strndup(const char *s, size_t n)
{
    char *p = (char *)malloc(n + 1);
    if (!p) {
        return NULL;
    }

    if (n > 0) {
        memcpy(p, s, n);
    }

    p[n] = '\0';
    return p;
}

static char *bjs_strndup_lower(const char *s, size_t n)
{
    size_t i;

    char *p = (char *)malloc(n + 1);
    if (!p) {
        return NULL;
    }

    for (i = 0; i < n; i++) {
        p[i] = (char)bnet_ch_lo((unsigned char)s[i]);
    }
    p[n] = '\0';
    return p;
}

static double bjs_now_ms(const BrowserJs *js)
{
    LARGE_INTEGER cnt;

    if (js && js->qpc_freq.QuadPart > 0) {
        QueryPerformanceCounter(&cnt);
        return (double)cnt.QuadPart * 1000.0 / (double)js->qpc_freq.QuadPart;
    }

    return bnet_now_ms();
}

static void bjs_console_append(BrowserJs *js, const char *prefix, const char *text)
{
    size_t plen, tlen;

    if (!js) {
        return;
    }

    if (!prefix) {
        prefix = "";
    }

    if (!text) {
        text = "";
    }

    plen = strlen(prefix);
    tlen = strlen(text);

    if (!js->console_buf) {
        js->console_cap = 1024;

        js->console_buf = (char *)malloc(js->console_cap);
        if (!js->console_buf) {
            js->console_cap = 0;
            return;
        }

        js->console_buf[0] = '\0';
        js->console_len = 0;
    }

    if (js->console_len + 1 >= BJS_MAX_CONSOLE) {
        return;
    }

    if (plen > 0) {
        bnet_append_buf(&js->console_buf, &js->console_len, &js->console_cap, prefix, plen,
                        BJS_MAX_CONSOLE - 2);
    }

    if (tlen > 0) {
        bnet_append_buf(&js->console_buf, &js->console_len, &js->console_cap, text, tlen,
                        BJS_MAX_CONSOLE - 2);
    }

    bnet_append_buf(&js->console_buf, &js->console_len, &js->console_cap, "\n", 1,
                    BJS_MAX_CONSOLE - 1);

    if (js->console_buf) {
        js->console_buf[js->console_len] = '\0';
    }
}

static void bjs_compute_origin(const char *url, char *out, size_t cap)
{
    BUrl u;

    if (!url || !url[0] || !bnet_parse_url(url, &u, NULL, 0)) {
        snprintf(out, cap, "null");
        return;
    }

    if ((u.is_https && u.port == INTERNET_DEFAULT_HTTPS_PORT) ||
        (!u.is_https && u.port == INTERNET_DEFAULT_HTTP_PORT)) {
        snprintf(out, cap, "%s://%s", u.is_https ? "https" : "http", u.host);
    } else {
        snprintf(out, cap, "%s://%s:%u", u.is_https ? "https" : "http", u.host, (unsigned)u.port);
    }
}

static JsNode *bjs_node_create(BrowserJs *js, JsNodeType type, const char *tag_or_text)
{
    JsNode *n;

    if (!js || js->next_nid >= BJS_MAX_NODES) {
        return NULL;
    }

    if (js->next_nid >= js->nodes_cap) {
        int ncap = js->nodes_cap ? js->nodes_cap * 2 : 256;
        if (ncap > BJS_MAX_NODES) {
            ncap = BJS_MAX_NODES;
        }

        JsNode **arr = (JsNode **)realloc(js->nodes, (size_t)ncap * sizeof(JsNode *));
        if (!arr) {
            return NULL;
        }

        memset(arr + js->nodes_cap, 0, (size_t)(ncap - js->nodes_cap) * sizeof(JsNode *));
        js->nodes = arr;
        js->nodes_cap = ncap;
    }

    n = (JsNode *)calloc(1, sizeof(JsNode));
    if (!n) {
        return NULL;
    }

    n->nid = js->next_nid++;
    n->type = type;

    if (type == JSN_ELEMENT) {
        n->tag =
            tag_or_text ? bjs_strndup_lower(tag_or_text, strlen(tag_or_text)) : bjs_strdup("div");
    } else if (type == JSN_TEXT || type == JSN_COMMENT) {
        n->text = bjs_strdup(tag_or_text ? tag_or_text : "");
    }

    js->nodes[n->nid] = n;
    return n;
}

static JsNode *bjs_get_node(const BrowserJs *js, int nid)
{
    return (js && nid >= 0 && nid < js->next_nid) ? js->nodes[nid] : NULL;
}

static void bjs_node_free_fields(JsNode *n)
{
    int i;

    if (!n) {
        return;
    }

    free(n->tag);
    free(n->text);
    for (i = 0; i < n->attr_count; i++) {
        free(n->attrs[i].name);
        free(n->attrs[i].value);
    }
    free(n->attrs);
    free(n);
}

static void bjs_node_detach(JsNode *child)
{
    JsNode *p;

    if (!child || !child->parent) {
        return;
    }

    p = child->parent;

    if (child->prev_sibling) {
        child->prev_sibling->next_sibling = child->next_sibling;
    } else {
        p->first_child = child->next_sibling;
    }

    if (child->next_sibling) {
        child->next_sibling->prev_sibling = child->prev_sibling;
    } else {
        p->last_child = child->prev_sibling;
    }

    child->parent = child->prev_sibling = child->next_sibling = NULL;
}

static int bjs_is_ancestor(const JsNode *anc, const JsNode *node)
{
    for (; node; node = node->parent) {
        if (node == anc) {
            return 1;
        }
    }
    return 0;
}

static void bjs_node_append(JsNode *parent, JsNode *child)
{
    if (!parent || !child || parent == child) {
        return;
    }

    if (child->type == JSN_FRAGMENT) {
        JsNode *c = child->first_child;
        while (c) {
            JsNode *next = c->next_sibling;
            bjs_node_append(parent, c);
            c = next;
        }
        return;
    }

    if (bjs_is_ancestor(child, parent)) {
        return;
    }

    bjs_node_detach(child);
    child->parent = parent;
    child->prev_sibling = parent->last_child;
    child->next_sibling = NULL;

    if (parent->last_child) {
        parent->last_child->next_sibling = child;
    } else {
        parent->first_child = child;
    }

    parent->last_child = child;
}

static void bjs_node_insert_before(JsNode *parent, JsNode *child, JsNode *ref)
{
    if (!parent || !child || parent == child) {
        return;
    }

    if (!ref || ref->parent != parent) {
        bjs_node_append(parent, child);
        return;
    }

    if (child == ref) {
        return;
    }

    if (child->type == JSN_FRAGMENT) {
        JsNode *c = child->first_child;
        while (c) {
            JsNode *next = c->next_sibling;
            bjs_node_insert_before(parent, c, ref);
            c = next;
        }
        return;
    }

    if (bjs_is_ancestor(child, parent)) {
        return;
    }

    bjs_node_detach(child);
    child->parent = parent;
    child->next_sibling = ref;
    child->prev_sibling = ref->prev_sibling;

    if (ref->prev_sibling) {
        ref->prev_sibling->next_sibling = child;
    } else {
        parent->first_child = child;
    }

    ref->prev_sibling = child;
}

static void bjs_node_insert_after(JsNode *parent, JsNode *child, JsNode *ref)
{
    if (!ref || ref->parent != parent) {
        bjs_node_append(parent, child);
    } else {
        bjs_node_insert_before(parent, child, ref->next_sibling);
    }
}

static const char *bjs_node_get_attr(const JsNode *n, const char *name)
{
    int i;

    if (!n || !name || n->type != JSN_ELEMENT) {
        return NULL;
    }

    for (i = 0; i < n->attr_count; i++) {
        if (bnet_str_ieq(n->attrs[i].name, name)) {
            return n->attrs[i].value;
        }
    }
    return NULL;
}

static int bjs_node_set_attr(JsNode *n, const char *name, const char *val)
{
    int i;
    char *lname;

    if (!n || !name || !name[0] || n->type != JSN_ELEMENT) {
        return 0;
    }

    if (!val) {
        val = "";
    }

    for (i = 0; i < n->attr_count; i++) {
        if (bnet_str_ieq(n->attrs[i].name, name)) {
            char *nv = bjs_strdup(val);
            if (!nv) {
                return 0;
            }

            free(n->attrs[i].value);
            n->attrs[i].value = nv;
            return 1;
        }
    }

    if (n->attr_count >= n->attr_cap) {
        int ncap = n->attr_cap ? n->attr_cap * 2 : 4;

        JsAttr *na = (JsAttr *)realloc(n->attrs, (size_t)ncap * sizeof(JsAttr));
        if (!na) {
            return 0;
        }

        n->attrs = na;
        n->attr_cap = ncap;
    }

    lname = bjs_strndup_lower(name, strlen(name));
    if (!lname) {
        return 0;
    }

    n->attrs[n->attr_count].name = lname;
    n->attrs[n->attr_count].value = bjs_strdup(val);
    n->attr_count++;
    return 1;
}

static void bjs_node_remove_attr(JsNode *n, const char *name)
{
    int i;

    if (!n || !name || n->type != JSN_ELEMENT) {
        return;
    }

    for (i = 0; i < n->attr_count; i++) {
        if (bnet_str_ieq(n->attrs[i].name, name)) {
            free(n->attrs[i].name);
            free(n->attrs[i].value);

            if (i + 1 < n->attr_count) {
                memmove(&n->attrs[i], &n->attrs[i + 1],
                        (size_t)(n->attr_count - i - 1) * sizeof(JsAttr));
            }

            n->attr_count--;
            return;
        }
    }
}

static JsNode *bjs_node_clone(BrowserJs *js, const JsNode *src, int deep)
{
    JsNode *dst;
    int i;

    if (!src) {
        return NULL;
    }

    dst = bjs_node_create(js, src->type, src->type == JSN_ELEMENT ? src->tag : src->text);
    if (!dst) {
        return NULL;
    }

    for (i = 0; i < src->attr_count; i++) {
        bjs_node_set_attr(dst, src->attrs[i].name, src->attrs[i].value);
    }

    if (deep) {
        const JsNode *c;
        for (c = src->first_child; c; c = c->next_sibling) {
            JsNode *cc = bjs_node_clone(js, c, 1);
            if (cc) {
                bjs_node_append(dst, cc);
            }
        }
    }

    return dst;
}

static void bjs_collect_text(const JsNode *n, char **buf, size_t *len, size_t *cap)
{
    const JsNode *c;

    if (!n) {
        return;
    }

    if (n->type == JSN_TEXT) {
        if (n->text && n->text[0]) {
            bnet_append_buf(buf, len, cap, n->text, strlen(n->text), BJS_MAX_HTML_OUT);
        }

        return;
    }

    if (n->type == JSN_ELEMENT || n->type == JSN_DOCUMENT || n->type == JSN_FRAGMENT) {
        for (c = n->first_child; c; c = c->next_sibling) {
            bjs_collect_text(c, buf, len, cap);
        }
    }
}

static JsNode *bjs_find_by_id(JsNode *root, const char *id)
{
    JsNode *c;

    if (!root || !id || !id[0]) {
        return NULL;
    }

    if (root->type == JSN_ELEMENT) {
        const char *v = bjs_node_get_attr(root, "id");
        if (v && strcmp(v, id) == 0) {
            return root;
        }
    }

    for (c = root->first_child; c; c = c->next_sibling) {
        JsNode *found = bjs_find_by_id(c, id);
        if (found) {
            return found;
        }
    }
    return NULL;
}

static JsNode *bjs_find_first_tag(JsNode *root, const char *tag)
{
    JsNode *c;

    if (!root) {
        return NULL;
    }

    if (root->type == JSN_ELEMENT && root->tag && bnet_str_ieq(root->tag, tag)) {
        return root;
    }

    for (c = root->first_child; c; c = c->next_sibling) {
        JsNode *found = bjs_find_first_tag(c, tag);
        if (found) {
            return found;
        }
    }
    return NULL;
}

/* ============================================================================
 * HTML Parser, Entity Decoder & Serializer
 * ============================================================================ */

static int bjs_is_void_tag(const char *tag)
{
    static const char *const k_void[] = {"area",  "base",   "br",    "col",  "embed",
                                         "hr",    "img",    "input", "link", "meta",
                                         "param", "source", "track", "wbr",  NULL};
    int i;
    for (i = 0; k_void[i]; i++) {
        if (strcmp(tag, k_void[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static int bjs_is_svg_void_tag(const char *tag)
{
    static const char *const k_svg[] = {"path",    "circle", "rect", "line",  "polygon", "polyline",
                                        "ellipse", "use",    "stop", "image", NULL};
    int i;
    for (i = 0; k_svg[i]; i++) {
        if (strcmp(tag, k_svg[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static void bjs_append_utf8(char **buf, size_t *len, size_t *cap, unsigned cp)
{
    char tmp[4];
    size_t n = 0;

    if (cp == 0 || cp > 0x10FFFF) {
        return;
    }

    if (cp < 0x80) {
        tmp[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        tmp[0] = (char)(0xC0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        tmp[0] = (char)(0xE0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        tmp[0] = (char)(0xF0 | (cp >> 18));
        tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }

    bnet_append_buf(buf, len, cap, tmp, n, BJS_MAX_HTML_OUT);
}

static char *bjs_decode_entities(const char *s, size_t n)
{
    static const struct {
        const char *name;
        unsigned cp;
    } k_ent[] = {{"amp", '&'},      {"lt", '<'},       {"gt", '>'},       {"quot", '"'},
                 {"apos", '\''},    {"nbsp", 0xA0},    {"copy", 0xA9},    {"reg", 0xAE},
                 {"trade", 0x2122}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"hellip", 0x2026},
                 {"laquo", 0xAB},   {"raquo", 0xBB},   {"rsquo", 0x2019}, {"lsquo", 0x2018},
                 {"rdquo", 0x201D}, {"ldquo", 0x201C}, {"times", 0xD7},   {"deg", 0xB0},
                 {"bull", 0x2022},  {"euro", 0x20AC},  {"larr", 0x2190},  {"rarr", 0x2192},
                 {"uarr", 0x2191},  {"darr", 0x2193},  {"sect", 0xA7},    {"middot", 0xB7},
                 {"plusmn", 0xB1},  {"divide", 0xF7},  {"frac12", 0xBD},  {"frac14", 0xBC},
                 {"frac34", 0xBE}};
    char *out = NULL;
    size_t len = 0, cap = 0, i = 0;
    while (i < n) {
        if (s[i] == '&') {
            size_t j = i + 1;
            while (j < n && j - i <= 12 && s[j] != ';' && s[j] != '&' &&
                   !isspace((unsigned char)s[j])) {
                j++;
            }

            if (j < n && s[j] == ';') {
                size_t elen = j - (i + 1), k;
                const char *ent = s + i + 1;
                unsigned cp = 0;
                int matched = 0;

                if (elen >= 2 && ent[0] == '#') {
                    matched = 1;

                    if (ent[1] == 'x' || ent[1] == 'X') {
                        if (elen == 2) {
                            matched = 0;
                        }

                        for (k = 2; k < elen && matched; k++) {
                            char c = ent[k];
                            if (c >= '0' && c <= '9') {
                                cp = cp * 16 + (unsigned)(c - '0');
                            } else if (c >= 'a' && c <= 'f') {
                                cp = cp * 16 + (unsigned)(c - 'a' + 10);
                            } else if (c >= 'A' && c <= 'F') {
                                cp = cp * 16 + (unsigned)(c - 'A' + 10);
                            } else {
                                matched = 0;
                            }
                        }
                    } else {
                        for (k = 1; k < elen && matched; k++) {
                            if (ent[k] >= '0' && ent[k] <= '9') {
                                cp = cp * 10 + (unsigned)(ent[k] - '0');
                            } else {
                                matched = 0;
                            }
                        }
                    }
                } else {
                    for (k = 0; k < sizeof(k_ent) / sizeof(k_ent[0]); k++) {
                        if (strlen(k_ent[k].name) == elen &&
                            memcmp(ent, k_ent[k].name, elen) == 0) {
                            cp = k_ent[k].cp;
                            matched = 1;
                            break;
                        }
                    }
                }

                if (matched && cp > 0) {
                    bjs_append_utf8(&out, &len, &cap, cp);
                    i = j + 1;
                    continue;
                }
            }
        }

        bnet_append_buf(&out, &len, &cap, &s[i], 1, BJS_MAX_HTML_OUT);
        i++;
    }

    if (!out) {
        return bjs_strdup("");
    }

    out[len] = '\0';
    return out;
}

static void bjs_parse_html_into(BrowserJs *js, JsNode *container, const char *html, size_t html_len,
                                int is_doc)
{
    JsNode *stack[256];
    int sp = 0;
    size_t i = 0;

    if (!js || !container || !html || html_len == 0) {
        return;
    }

    stack[0] = container;

    while (i < html_len) {
        if (html[i] == '<') {
            if (i + 3 < html_len && memcmp(html + i, "<!--", 4) == 0) {
                size_t start = i + 4, end = start;
                while (end + 2 < html_len && memcmp(html + end, "-->", 3) != 0) {
                    end++;
                }
                char *ct = bjs_strndup(html + start, end - start);
                JsNode *cn = bjs_node_create(js, JSN_COMMENT, ct ? ct : "");
                free(ct);

                if (cn) {
                    bjs_node_append(stack[sp], cn);
                }

                i = (end + 2 < html_len) ? end + 3 : html_len;
                continue;
            }

            if (i + 8 < html_len && memcmp(html + i, "<![CDATA[", 9) == 0) {
                size_t start = i + 9, end = start;
                while (end + 2 < html_len && memcmp(html + end, "]]>", 3) != 0) {
                    end++;
                }
                char *t = bjs_strndup(html + start, end - start);
                JsNode *tn = bjs_node_create(js, JSN_TEXT, t ? t : "");
                free(t);

                if (tn) {
                    bjs_node_append(stack[sp], tn);
                }

                i = (end + 2 < html_len) ? end + 3 : html_len;
                continue;
            }

            if (i + 1 < html_len && (html[i + 1] == '!' || html[i + 1] == '?')) {
                if (is_doc && i + 9 <= html_len && bnet_str_iprefix(html + i, "<!doctype")) {
                    js->has_doctype = 1;
                }

                i += 2;
                while (i < html_len && html[i] != '>') {
                    i++;
                }

                if (i < html_len) {
                    i++;
                }

                continue;
            }

            if (i + 1 < html_len && html[i + 1] == '/') {
                size_t ts = i + 2, te = ts;
                while (te < html_len && (isalnum((unsigned char)html[te]) || html[te] == '-' ||
                                         html[te] == '_' || html[te] == ':')) {
                    te++;
                }
                char *tn = bjs_strndup_lower(html + ts, te - ts);
                i = te;
                while (i < html_len && html[i] != '>') {
                    i++;
                }

                if (i < html_len) {
                    i++;
                }

                if (tn && tn[0]) {
                    int k;
                    for (k = sp; k >= 1; k--) {
                        if (stack[k]->tag && strcmp(stack[k]->tag, tn) == 0) {
                            sp = k - 1;
                            break;
                        }
                    }
                }

                free(tn);
                continue;
            }

            if (i + 1 < html_len && isalpha((unsigned char)html[i + 1])) {
                size_t ts = i + 1, te = ts;
                int self_close = 0;
                JsNode *el;
                char *tname;
                while (te < html_len && (isalnum((unsigned char)html[te]) || html[te] == '-' ||
                                         html[te] == '_' || html[te] == ':')) {
                    te++;
                }
                tname = bjs_strndup_lower(html + ts, te - ts);
                i = te;

                if (!tname) {
                    break;
                }

                /* Implicit closing for common HTML elements */
                if (sp >= 1 && stack[sp]->tag) {
                    const char *top = stack[sp]->tag;
                    if ((strcmp(tname, "p") == 0 && strcmp(top, "p") == 0) ||
                        (strcmp(tname, "li") == 0 && strcmp(top, "li") == 0) ||
                        ((strcmp(tname, "dt") == 0 || strcmp(tname, "dd") == 0) &&
                         (strcmp(top, "dt") == 0 || strcmp(top, "dd") == 0)) ||
                        ((strcmp(tname, "td") == 0 || strcmp(tname, "th") == 0) &&
                         (strcmp(top, "td") == 0 || strcmp(top, "th") == 0)) ||
                        (strcmp(tname, "option") == 0 && strcmp(top, "option") == 0)) {
                        sp--;
                    } else if (strcmp(tname, "tr") == 0) {
                        while (sp >= 1 && stack[sp]->tag &&
                               (strcmp(stack[sp]->tag, "td") == 0 ||
                                strcmp(stack[sp]->tag, "th") == 0 ||
                                strcmp(stack[sp]->tag, "tr") == 0)) {
                            sp--;
                        }
                    }
                }

                el = bjs_node_create(js, JSN_ELEMENT, tname);
                if (!el) {
                    free(tname);
                    break;
                }

                while (i < html_len) {
                    while (i < html_len && isspace((unsigned char)html[i])) {
                        i++;
                    }

                    if (i >= html_len) {
                        break;
                    }

                    if (html[i] == '>') {
                        i++;
                        break;
                    }

                    if (html[i] == '/' && i + 1 < html_len && html[i + 1] == '>') {
                        self_close = 1;
                        i += 2;
                        break;
                    }

                    if (html[i] == '/') {
                        i++;
                        continue;
                    }

                    size_t as = i;
                    while (i < html_len && !isspace((unsigned char)html[i]) && html[i] != '=' &&
                           html[i] != '>' && html[i] != '/') {
                        i++;
                    }
                    char *aname = (i > as) ? bjs_strndup_lower(html + as, i - as) : NULL;
                    char *aval = NULL;
                    while (i < html_len && isspace((unsigned char)html[i])) {
                        i++;
                    }

                    if (i < html_len && html[i] == '=') {
                        i++;
                        while (i < html_len && isspace((unsigned char)html[i])) {
                            i++;
                        }

                        if (i < html_len && (html[i] == '"' || html[i] == '\'')) {
                            char q = html[i++];
                            size_t vs = i;
                            while (i < html_len && html[i] != q) {
                                i++;
                            }
                            aval = bjs_decode_entities(html + vs, i - vs);

                            if (i < html_len && html[i] == q) {
                                i++;
                            }
                        } else {
                            size_t vs = i;
                            while (i < html_len && !isspace((unsigned char)html[i]) &&
                                   html[i] != '>') {
                                i++;
                            }
                            aval = bjs_decode_entities(html + vs, i - vs);
                        }
                    } else {
                        aval = bjs_strdup("");
                    }

                    if (aname && aname[0]) {
                        if (!bjs_node_get_attr(el, aname)) {
                            bjs_node_set_attr(el, aname, aval ? aval : "");
                        }

                        if (is_doc && strcmp(aname, "onclick") == 0) {
                            js->dirty = 1;
                        }
                    }

                    free(aname);
                    free(aval);
                }
                bjs_node_append(stack[sp], el);

                /* Raw text tags: <script> and <style> */
                if (!self_close && (strcmp(tname, "script") == 0 || strcmp(tname, "style") == 0)) {
                    size_t rs = i, re = html_len, ce = html_len, tl = strlen(tname), p = rs;
                    while (p + 2 + tl <= html_len) {
                        if (html[p] == '<' && html[p + 1] == '/') {
                            size_t k;
                            int m = 1;
                            for (k = 0; k < tl; k++) {
                                if (bnet_ch_lo((unsigned char)html[p + 2 + k]) != tname[k]) {
                                    m = 0;
                                    break;
                                }
                            }

                            if (m && (p + 2 + tl == html_len || html[p + 2 + tl] == '>' ||
                                      isspace((unsigned char)html[p + 2 + tl]) ||
                                      html[p + 2 + tl] == '/')) {
                                re = p;
                                p += 2 + tl;
                                while (p < html_len && html[p] != '>') {
                                    p++;
                                }
                                ce = (p < html_len) ? p + 1 : html_len;
                                break;
                            }
                        }

                        p++;
                    }

                    if (re > rs) {
                        char *raw = bjs_strndup(html + rs, re - rs);
                        JsNode *tn = bjs_node_create(js, JSN_TEXT, raw ? raw : "");
                        free(raw);

                        if (tn) {
                            bjs_node_append(el, tn);
                        }
                    }

                    i = ce;
                } else if (!bjs_is_void_tag(tname) && !(self_close && bjs_is_svg_void_tag(tname))) {
                    if (sp < 255) {
                        stack[++sp] = el;
                    }
                }

                free(tname);
                continue;
            }
        }

        {
            size_t ts = i++;
            while (i < html_len && html[i] != '<') {
                i++;
            }
            char *dec = bjs_decode_entities(html + ts, i - ts);
            JsNode *tn = bjs_node_create(js, JSN_TEXT, dec ? dec : "");
            free(dec);

            if (tn) {
                bjs_node_append(stack[sp], tn);
            }
        }
    }
}

static void bjs_set_title_norm(BrowserJs *js, const char *s)
{
    size_t o = 0;
    int sp = 0;

    if (!js) {
        return;
    }

    if (!s) {
        js->title[0] = 0;
        return;
    }

    while (*s && ((unsigned char)*s <= ' ')) {
        s++;
    }
    for (; *s && o + 1 < sizeof(js->title); s++) {
        if ((unsigned char)*s <= ' ') {
            sp = 1;
        } else {
            if (sp && o > 0 && o + 1 < sizeof(js->title)) {
                js->title[o++] = ' ';
            }

            sp = 0;
            js->title[o++] = *s;
        }
    }
    js->title[o] = 0;
}

static void bjs_ensure_doc_structure(BrowserJs *js)
{
    JsNode *html_el, *head_el, *body_el, *title_el;

    if (!js || !js->doc) {
        return;
    }

    html_el = bjs_find_first_tag(js->doc, "html");
    if (!html_el) {
        JsNode *c = js->doc->first_child;
        html_el = bjs_node_create(js, JSN_ELEMENT, "html");
        head_el = bjs_node_create(js, JSN_ELEMENT, "head");

        body_el = bjs_node_create(js, JSN_ELEMENT, "body");
        if (!html_el || !head_el || !body_el) {
            return;
        }

        bjs_node_append(html_el, head_el);
        bjs_node_append(html_el, body_el);
        while (c) {
            JsNode *next = c->next_sibling;

            if (c->type == JSN_ELEMENT && c->tag &&
                (strcmp(c->tag, "title") == 0 || strcmp(c->tag, "meta") == 0 ||
                 strcmp(c->tag, "link") == 0 || strcmp(c->tag, "base") == 0)) {
                bjs_node_append(head_el, c);
            } else {
                bjs_node_append(body_el, c);
            }

            c = next;
        }
        bjs_node_append(js->doc, html_el);
    } else {
        head_el = bjs_find_first_tag(html_el, "head");
        body_el = bjs_find_first_tag(html_el, "body");

        if (!head_el && (head_el = bjs_node_create(js, JSN_ELEMENT, "head")) != NULL) {
            bjs_node_insert_before(html_el, head_el, html_el->first_child);
        }

        if (!body_el && (body_el = bjs_node_create(js, JSN_ELEMENT, "body")) != NULL) {
            bjs_node_append(html_el, body_el);
        }
    }

    title_el = bjs_find_first_tag(js->doc, "title");
    if (title_el) {
        char *tb = NULL;
        size_t tl = 0, tc = 0;
        bjs_collect_text(title_el, &tb, &tl, &tc);

        if (tb) {
            bjs_set_title_norm(js, tb);
            free(tb);
        }
    }
}

static int bjs_is_html_entity(const char *s)
{
    int k = 1;

    if (!s || s[0] != '&') {
        return 0;
    }

    if (s[1] == '#') {
        k = 2;
        if (s[k] == 'x' || s[k] == 'X') {
            k++;
            int n = 0;
            while (isxdigit((unsigned char)s[k]) && n < 7) {
                k++;
                n++;
            }
            return n > 0 && s[k] == ';';
        } else {
            int n = 0;
            while (isdigit((unsigned char)s[k]) && n < 8) {
                k++;
                n++;
            }
            return n > 0 && s[k] == ';';
        }
    }

    if (!isalpha((unsigned char)s[1])) {
        return 0;
    }

    while (isalnum((unsigned char)s[k]) && k < 33) {
        k++;
    }
    return k > 2 && s[k] == ';';
}

static void bjs_append_escaped(char **buf, size_t *len, size_t *cap, const char *s, int is_attr)
{
    if (!s) {
        return;
    }

    for (; *s; s++) {
        const char *rep = NULL;

        if (*s == '&') {
            if (!is_attr && bjs_is_html_entity(s)) {
                rep = NULL;
            } else {
                rep = "&amp;";
            }
        } else if (*s == '<') {
            rep = "&lt;";
        } else if (*s == '>') {
            rep = "&gt;";
        } else if (is_attr && *s == '"') {
            rep = "&quot;";
        }

        bnet_append_buf(buf, len, cap, rep ? rep : s, rep ? strlen(rep) : 1, BJS_MAX_HTML_OUT);
    }
}

static void bjs_serialize_node_d(const JsNode *n, char **buf, size_t *len, size_t *cap,
                                 int for_render, int depth)
{
    const JsNode *c;
    int i;

    if (!n || depth > 96) {
        return;
    }

    if (n->type == JSN_DOCUMENT || n->type == JSN_FRAGMENT) {
        for (c = n->first_child; c; c = c->next_sibling) {
            bjs_serialize_node_d(c, buf, len, cap, for_render, depth + 1);
        }
    } else if (n->type == JSN_TEXT) {
        bjs_append_escaped(buf, len, cap, n->text, 0);
    } else if (n->type == JSN_COMMENT) {
        if (!for_render) {
            bnet_append_buf(buf, len, cap, "<!--", 4, BJS_MAX_HTML_OUT);

            if (n->text && n->text[0]) {
                bnet_append_buf(buf, len, cap, n->text, strlen(n->text), BJS_MAX_HTML_OUT);
            }

            bnet_append_buf(buf, len, cap, "-->", 3, BJS_MAX_HTML_OUT);
        }
    } else if (n->type == JSN_ELEMENT) {
        const char *tag = n->tag ? n->tag : "div";

        int is_script = (strcmp(tag, "script") == 0), is_style = (strcmp(tag, "style") == 0);
        if (for_render && (is_script || strcmp(tag, "noscript") == 0)) {
            return;
        }

        bnet_append_buf(buf, len, cap, "<", 1, BJS_MAX_HTML_OUT);
        bnet_append_buf(buf, len, cap, tag, strlen(tag), BJS_MAX_HTML_OUT);
        for (i = 0; i < n->attr_count; i++) {
            if (for_render && strcmp(n->attrs[i].name, "data-bjs-id") == 0) {
                continue;
            }

            bnet_append_buf(buf, len, cap, " ", 1, BJS_MAX_HTML_OUT);
            bnet_append_buf(buf, len, cap, n->attrs[i].name, strlen(n->attrs[i].name),
                            BJS_MAX_HTML_OUT);
            bnet_append_buf(buf, len, cap, "=\"", 2, BJS_MAX_HTML_OUT);
            bjs_append_escaped(buf, len, cap, n->attrs[i].value, 1);
            bnet_append_buf(buf, len, cap, "\"", 1, BJS_MAX_HTML_OUT);
        }

        if (for_render && (n->has_listener || bjs_node_get_attr(n, "onclick") != NULL)) {
            char idbuf[40];

            int idlen = snprintf(idbuf, sizeof(idbuf), " data-bjs-id=\"%d\"", n->nid);
            if (idlen > 0) {
                bnet_append_buf(buf, len, cap, idbuf, (size_t)idlen, BJS_MAX_HTML_OUT);
            }
        }

        bnet_append_buf(buf, len, cap, ">", 1, BJS_MAX_HTML_OUT);

        if (!bjs_is_void_tag(tag)) {
            if (is_style || is_script) {
                for (c = n->first_child; c; c = c->next_sibling) {
                    if (c->type == JSN_TEXT && c->text && c->text[0]) {
                        bnet_append_buf(buf, len, cap, c->text, strlen(c->text), BJS_MAX_HTML_OUT);
                    }
                }
            } else {
                for (c = n->first_child; c; c = c->next_sibling) {
                    bjs_serialize_node_d(c, buf, len, cap, for_render, depth + 1);
                }
            }

            bnet_append_buf(buf, len, cap, "</", 2, BJS_MAX_HTML_OUT);
            bnet_append_buf(buf, len, cap, tag, strlen(tag), BJS_MAX_HTML_OUT);
            bnet_append_buf(buf, len, cap, ">", 1, BJS_MAX_HTML_OUT);
        }
    }
}

static void bjs_serialize_node(const JsNode *n, char **buf, size_t *len, size_t *cap,
                               int for_render)
{
    bjs_serialize_node_d(n, buf, len, cap, for_render, 0);
}

/* ============================================================================
 * QuickJS Interrupts, Exception Logging & Microtask/Timer Drain
 * ============================================================================ */

static int bjs_interrupt_handler(JSRuntime *rt, void *opaque)
{
    BrowserJs *js = (BrowserJs *)opaque;
    double now;
    (void)rt;

    if (!js) {
        return 0;
    }

    now = bjs_now_ms(js);
    if ((js->script_deadline_ms > 0.0 && now >= js->script_deadline_ms) ||
        (js->page_deadline_ms > 0.0 && now >= js->page_deadline_ms)) {
        js->interrupted = 1;
        return 1;
    }

    return 0;
}

static void bjs_log_exception(BrowserJs *js)
{
    JSValue exc;
    const char *msg;

    if (!js || !js->ctx) {
        return;
    }

    exc = JS_GetException(js->ctx);
    msg = JS_ToCString(js->ctx, exc);
    bjs_console_append(js, "[error] ", msg ? msg : "(uncaught exception)");

    if (msg) {
        JS_FreeCString(js->ctx, msg);
    }

    if (JS_IsError(js->ctx, exc)) {
        JSValue st = JS_GetPropertyStr(js->ctx, exc, "stack");
        if (!JS_IsUndefined(st) && !JS_IsNull(st)) {
            const char *s = JS_ToCString(js->ctx, st);
            if (s && s[0]) {
                bjs_console_append(js, "", s);
            }

            if (s) {
                JS_FreeCString(js->ctx, s);
            }
        }

        JS_FreeValue(js->ctx, st);
    }

    JS_FreeValue(js->ctx, exc);
    js->error_count++;
}

static void bjs_drain_microtasks(BrowserJs *js)
{
    int guard = 0;

    if (!js || !js->rt) {
        return;
    }

    while (guard++ < 256) {
        JSContext *pctx = NULL;

        int r = JS_ExecutePendingJob(js->rt, &pctx);
        if (r == 0) {
            break;
        }

        if (r < 0) {
            bjs_log_exception(js);
            js->interrupted = 0;

            double now = bjs_now_ms(js);
            if ((js->page_deadline_ms > 0.0 && now >= js->page_deadline_ms) ||
                (js->script_deadline_ms > 0.0 && now >= js->script_deadline_ms)) {
                break;
            }
        }
    }
}

static void bjs_drain_timers(BrowserJs *js, int immediate_mode, int max_fires)
{
    JSValue global, fn;
    int i;

    if (!js || !js->ctx) {
        return;
    }

    bjs_drain_microtasks(js);
    global = JS_GetGlobalObject(js->ctx);
    fn = JS_GetPropertyStr(js->ctx, global, "__bjsRunNextTimer");
    JS_FreeValue(js->ctx, global);

    if (!JS_IsFunction(js->ctx, fn)) {
        JS_FreeValue(js->ctx, fn);
        return;
    }

    for (i = 0; i < max_fires; i++) {
        double now = bjs_now_ms(js);
        JSValue arg, res;
        int ran;

        if ((js->page_deadline_ms > 0.0 && now >= js->page_deadline_ms) ||
            (js->script_deadline_ms > 0.0 && now >= js->script_deadline_ms)) {
            break;
        }

        arg = JS_NewInt32(js->ctx, immediate_mode ? 1 : 0);
        res = JS_Call(js->ctx, fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(js->ctx, arg);

        if (JS_IsException(res)) {
            bjs_log_exception(js);
            js->interrupted = 0;
            bjs_drain_microtasks(js);
            continue;
        }

        ran = JS_ToBool(js->ctx, res);
        JS_FreeValue(js->ctx, res);

        if (ran <= 0) {
            break;
        }

        bjs_drain_microtasks(js);
    }
    JS_FreeValue(js->ctx, fn);
}

/* ============================================================================
 * Native C Primitives (grouped via magic dispatch)
 * ============================================================================ */

typedef struct BjsFetchCancel {
    double deadline_ms;
} BjsFetchCancel;
static int bjs_fetch_is_canceled(void *ctx)
{
    BjsFetchCancel *c = (BjsFetchCancel *)ctx;
    return c && bnet_now_ms() >= c->deadline_ms;
}

static JSValue n_env(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic)
{
    BrowserJs *js = (BrowserJs *)JS_GetContextOpaque(ctx);
    (void)this_val;

    if (magic == 0) {
        return JS_NewFloat64(ctx, bjs_now_ms(js) - js->start_ms);
    }

    if (magic == 1) {
        return JS_NewString(ctx, js->page_url);
    }

    if (magic == 2) {
        return JS_NewString(ctx, js->title);
    }

    if (magic == 3) {
        return JS_NewString(ctx, js->cookie);
    }

    if (magic == 4) { /* console(lvl, msg) */
        const char *lvl = (argc >= 1) ? JS_ToCString(ctx, argv[0]) : NULL;
        const char *msg = (argc >= 2) ? JS_ToCString(ctx, argv[1]) : NULL;
        char pfx[32];
        snprintf(pfx, sizeof(pfx), "[%s] ", (lvl && lvl[0]) ? lvl : "log");
        bjs_console_append(js, pfx, msg ? msg : "");

        if (lvl) {
            JS_FreeCString(ctx, lvl);
        }

        if (msg) {
            JS_FreeCString(ctx, msg);
        }

        return JS_UNDEFINED;
    }

    if (magic == 5) { /* reportError(msg) */
        const char *msg = (argc >= 1) ? JS_ToCString(ctx, argv[0]) : NULL;
        bjs_console_append(js, "[error] ", msg ? msg : "(error)");

        if (msg) {
            JS_FreeCString(ctx, msg);
        }

        js->error_count++;
        return JS_UNDEFINED;
    }

    if (magic == 6) { /* resolveUrl([base,] rel) */
        const char *base = NULL, *rel = NULL;
        char out[BNET_MAX_URL];

        if (argc < 1) {
            return JS_NewString(ctx, js->page_url);
        }

        if (argc == 1) {
            rel = JS_ToCString(ctx, argv[0]);
            bnet_resolve_rel_url(js->page_url, rel ? rel : "", out, sizeof(out));

            if (rel) {
                JS_FreeCString(ctx, rel);
            }
        } else {
            base = JS_ToCString(ctx, argv[0]);
            rel = JS_ToCString(ctx, argv[1]);
            bnet_resolve_rel_url((base && base[0]) ? base : js->page_url, rel ? rel : "", out,
                                 sizeof(out));

            if (base) {
                JS_FreeCString(ctx, base);
            }

            if (rel) {
                JS_FreeCString(ctx, rel);
            }
        }

        return JS_NewString(ctx, out);
    }

    if (magic == 7) { /* navigate(url) */
        const char *raw = (argc >= 1) ? JS_ToCString(ctx, argv[0]) : NULL;
        if (raw) {
            bnet_resolve_rel_url(js->page_url, raw, js->nav_url, sizeof(js->nav_url));
            js->has_nav = 1;
            JS_FreeCString(ctx, raw);
        }

        return JS_UNDEFINED;
    }

    if (magic == 8) { /* setTitle(s) */
        const char *s = (argc >= 1) ? JS_ToCString(ctx, argv[0]) : NULL;
        if (s) {
            JsNode *tel = bjs_find_first_tag(js->doc, "title");
            bjs_set_title_norm(js, s);

            if (!tel) {
                JsNode *head = bjs_find_first_tag(js->doc, "head");
                if (head && (tel = bjs_node_create(js, JSN_ELEMENT, "title")) != NULL) {
                    bjs_node_append(head, tel);
                }
            }

            if (tel) {
                while (tel->first_child) {
                    bjs_node_detach(tel->first_child);
                }

                JsNode *tn = bjs_node_create(js, JSN_TEXT, s);
                if (tn) {
                    bjs_node_append(tel, tn);
                }
            }

            js->dirty = 1;
            JS_FreeCString(ctx, s);
        }

        return JS_UNDEFINED;
    }

    if (magic == 9) { /* setCookie(s) */
        const char *s = (argc >= 1) ? JS_ToCString(ctx, argv[0]) : NULL;
        if (s) {
            const char *semi = strchr(s, ';');
            size_t kl = semi ? (size_t)(semi - s) : strlen(s);
            while (kl > 0 && isspace((unsigned char)s[kl - 1])) {
                kl--;
            }

            if (kl > 0) {
                char kv[512];

                if (kl >= sizeof(kv)) {
                    kl = sizeof(kv) - 1;
                }

                memcpy(kv, s, kl);
                kv[kl] = '\0';

                if (!js->cookie[0]) {
                    snprintf(js->cookie, sizeof(js->cookie), "%s", kv);
                } else {
                    size_t cur = strlen(js->cookie);
                    if (cur + kl + 3 < sizeof(js->cookie)) {
                        snprintf(js->cookie + cur, sizeof(js->cookie) - cur, "; %s", kv);
                    }
                }
            }

            JS_FreeCString(ctx, s);
        }

        return JS_UNDEFINED;
    }

    return JS_UNDEFINED;
}

static JSValue n_node(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv,
                      int magic)
{
    BrowserJs *js = (BrowserJs *)JS_GetContextOpaque(ctx);
    int a = -1, b = -1, c = -1;
    (void)this_val;

    if (argc >= 1) {
        JS_ToInt32(ctx, &a, argv[0]);
    }

    if (argc >= 2) {
        JS_ToInt32(ctx, &b, argv[1]);
    }

    if (argc >= 3) {
        JS_ToInt32(ctx, &c, argv[2]);
    }

    if (magic == 0) { /* docParts(0=doc,1=html,2=head,3=body,4=currentScript) */
        JsNode *n = (a == 0)   ? js->doc
                    : (a == 1) ? bjs_find_first_tag(js->doc, "html")
                    : (a == 2) ? bjs_find_first_tag(js->doc, "head")
                    : (a == 3) ? bjs_find_first_tag(js->doc, "body")
                    : (a == 4) ? js->current_script
                               : NULL;
        return JS_NewInt32(ctx, n ? n->nid : -1);
    }

    if (magic == 1) { /* createNode(type, tagOrText) */
        const char *s = (argc >= 2 && !JS_IsNull(argv[1]) && !JS_IsUndefined(argv[1]))
                            ? JS_ToCString(ctx, argv[1])
                            : NULL;
        JsNode *n = bjs_node_create(js, (JsNodeType)a, s);

        if (s) {
            JS_FreeCString(ctx, s);
        }

        return JS_NewInt32(ctx, n ? n->nid : -1);
    }

    if (magic == 2) { /* byId(id) */
        const char *id = (argc >= 1) ? JS_ToCString(ctx, argv[0]) : NULL;
        JsNode *f = (id && id[0]) ? bjs_find_by_id(js->doc, id) : NULL;

        if (id) {
            JS_FreeCString(ctx, id);
        }

        return JS_NewInt32(ctx, f ? f->nid : -1);
    }

    JsNode *n = bjs_get_node(js, a);

    if (magic == 3) {
        return JS_NewInt32(ctx, n ? (int)n->type : 0);
    }

    if (magic == 4) {
        return (n && n->type == JSN_ELEMENT && n->tag) ? JS_NewString(ctx, n->tag) : JS_NULL;
    }

    if (magic == 5) { /* rel(nid, 0=parent,1=first,2=last,3=prev,4=next) */
        JsNode *r = !n         ? NULL
                    : (b == 0) ? n->parent
                    : (b == 1) ? n->first_child
                    : (b == 2) ? n->last_child
                    : (b == 3) ? n->prev_sibling
                    : (b == 4) ? n->next_sibling
                               : NULL;
        return JS_NewInt32(ctx, r ? r->nid : -1);
    }

    if (magic == 6) { /* children(nid) */
        JSValue arr = JS_NewArray(ctx);
        uint32_t idx = 0;
        JsNode *ch;

        if (n) {
            for (ch = n->first_child; ch; ch = ch->next_sibling) {
                JS_SetPropertyUint32(ctx, arr, idx++, JS_NewInt32(ctx, ch->nid));
            }
        }

        return arr;
    }

    if (magic == 7) { /* appendChild(pid, cid) */
        JsNode *ch = bjs_get_node(js, b);
        if (!n || !ch) {
            return JS_FALSE;
        }

        bjs_node_append(n, ch);
        js->dirty = 1;
        return JS_TRUE;
    }

    if (magic == 8) { /* insertBefore(pid, cid, rid) */
        JsNode *ch = bjs_get_node(js, b), *ref = bjs_get_node(js, c);
        if (!n || !ch) {
            return JS_FALSE;
        }

        bjs_node_insert_before(n, ch, ref);
        js->dirty = 1;
        return JS_TRUE;
    }

    if (magic == 9) { /* removeChild(pid, cid) */
        JsNode *ch = bjs_get_node(js, b);
        if (!n || !ch || ch->parent != n) {
            return JS_FALSE;
        }

        bjs_node_detach(ch);
        js->dirty = 1;
        return JS_TRUE;
    }

    if (magic == 10) { /* replaceChild(pid, newId, oldId) */
        JsNode *nn = bjs_get_node(js, b), *on = bjs_get_node(js, c);
        if (!n || !nn || !on || on->parent != n) {
            return JS_FALSE;
        }

        bjs_node_insert_before(n, nn, on);
        bjs_node_detach(on);
        js->dirty = 1;
        return JS_TRUE;
    }

    if (magic == 11) { /* cloneNode(nid, deep) */
        int deep = (argc >= 2) ? JS_ToBool(ctx, argv[1]) : 0;
        JsNode *dst = bjs_node_clone(js, n, deep > 0);
        return JS_NewInt32(ctx, dst ? dst->nid : -1);
    }

    if (magic == 12) { /* markListener(nid) */
        if (n && n->type == JSN_ELEMENT) {
            n->has_listener = 1;
            js->dirty = 1;
        }

        return JS_UNDEFINED;
    }

    return JS_UNDEFINED;
}

static JSValue n_attr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv,
                      int magic)
{
    BrowserJs *js = (BrowserJs *)JS_GetContextOpaque(ctx);
    int nid = -1, i;
    JsNode *n;
    (void)this_val;

    if (argc >= 1) {
        JS_ToInt32(ctx, &nid, argv[0]);
    }

    n = bjs_get_node(js, nid);
    if (magic == 4) { /* getAttrs(nid) */
        JSValue arr = JS_NewArray(ctx);
        uint32_t idx = 0;

        if (n && n->type == JSN_ELEMENT) {
            for (i = 0; i < n->attr_count; i++) {
                JS_SetPropertyUint32(ctx, arr, idx++, JS_NewString(ctx, n->attrs[i].name));
                JS_SetPropertyUint32(ctx, arr, idx++, JS_NewString(ctx, n->attrs[i].value));
            }
        }

        return arr;
    }

    const char *name = (argc >= 2) ? JS_ToCString(ctx, argv[1]) : NULL;
    if (magic == 0) { /* getAttr */
        const char *v = (n && name) ? bjs_node_get_attr(n, name) : NULL;
        JSValue r = v ? JS_NewString(ctx, v) : JS_NULL;

        if (name) {
            JS_FreeCString(ctx, name);
        }

        return r;
    }

    if (magic == 1) { /* setAttr */
        const char *v = (argc >= 3) ? JS_ToCString(ctx, argv[2]) : NULL;

        if (n && name) {
            bjs_node_set_attr(n, name, v ? v : "");
            js->dirty = 1;
        }

        if (name) {
            JS_FreeCString(ctx, name);
        }

        if (v) {
            JS_FreeCString(ctx, v);
        }

        return JS_UNDEFINED;
    }

    if (magic == 2) { /* removeAttr */
        if (n && name) {
            bjs_node_remove_attr(n, name);
            js->dirty = 1;
        }

        if (name) {
            JS_FreeCString(ctx, name);
        }

        return JS_UNDEFINED;
    }

    if (magic == 3) { /* hasAttr */
        int has = (n && name && bjs_node_get_attr(n, name) != NULL);

        if (name) {
            JS_FreeCString(ctx, name);
        }

        return JS_NewBool(ctx, has != 0);
    }

    if (name) {
        JS_FreeCString(ctx, name);
    }

    return JS_UNDEFINED;
}

static JSValue n_html(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv,
                      int magic)
{
    BrowserJs *js = (BrowserJs *)JS_GetContextOpaque(ctx);
    int nid = -1;
    JsNode *n;
    (void)this_val;

    if (magic == 5) { /* docWrite(html) */
        size_t hlen = 0;

        const char *html = (argc >= 1) ? JS_ToCStringLen(ctx, &hlen, argv[0]) : NULL;
        if (html && hlen > 0) {
            JsNode *frag = bjs_node_create(js, JSN_FRAGMENT, NULL);
            if (frag) {
                bjs_parse_html_into(js, frag, html, hlen, 0);

                if (js->current_script && js->current_script->parent) {
                    JsNode *tp = js->current_script->parent;
                    JsNode *anchor = (js->write_after && js->write_after->parent == tp)
                                         ? js->write_after
                                         : js->current_script;
                    JsNode *c = frag->first_child;
                    while (c) {
                        JsNode *next = c->next_sibling;
                        bjs_node_insert_after(tp, c, anchor);
                        anchor = c;
                        c = next;
                    }
                    js->write_after = anchor;
                } else {
                    JsNode *body = bjs_find_first_tag(js->doc, "body");
                    bjs_node_append(body ? body : js->doc, frag);
                }

                js->dirty = 1;
            }
        }

        if (html) {
            JS_FreeCString(ctx, html);
        }

        return JS_UNDEFINED;
    }

    if (argc >= 1) {
        JS_ToInt32(ctx, &nid, argv[0]);
    }

    n = bjs_get_node(js, nid);
    if (!n) {
        return (magic == 0 || magic == 2) ? JS_NewString(ctx, "") : JS_UNDEFINED;
    }

    if (magic == 0) { /* getText */
        char *buf = NULL;
        size_t len = 0, cap = 0;
        JSValue res;

        if (n->type == JSN_TEXT || n->type == JSN_COMMENT) {
            return JS_NewString(ctx, n->text ? n->text : "");
        }

        bjs_collect_text(n, &buf, &len, &cap);
        res = JS_NewStringLen(ctx, buf ? buf : "", len);
        free(buf);
        return res;
    }

    if (magic == 1) { /* setText */
        const char *s = (argc >= 2) ? JS_ToCString(ctx, argv[1]) : NULL;
        if (s) {
            if (n->type == JSN_TEXT || n->type == JSN_COMMENT) {
                free(n->text);
                n->text = bjs_strdup(s);
            } else {
                while (n->first_child) {
                    bjs_node_detach(n->first_child);
                }

                if (s[0]) {
                    JsNode *tn = bjs_node_create(js, JSN_TEXT, s);
                    if (tn) {
                        bjs_node_append(n, tn);
                    }
                }

                if (n->type == JSN_ELEMENT && n->tag && strcmp(n->tag, "title") == 0) {
                    bjs_set_title_norm(js, s);
                }
            }

            js->dirty = 1;
            JS_FreeCString(ctx, s);
        }

        return JS_UNDEFINED;
    }

    if (magic == 2) { /* getInnerHTML(nid, outer) */
        int outer = (argc >= 2) ? JS_ToBool(ctx, argv[1]) : 0;
        char *buf = NULL;
        size_t len = 0, cap = 0;
        JsNode *c;
        JSValue res;

        if (outer > 0) {
            bjs_serialize_node(n, &buf, &len, &cap, 0);
        } else {
            for (c = n->first_child; c; c = c->next_sibling) {
                bjs_serialize_node(c, &buf, &len, &cap, 0);
            }
        }

        res = JS_NewStringLen(ctx, buf ? buf : "", len);
        free(buf);
        return res;
    }

    if (magic == 3 || magic == 4) { /* setInnerHTML / setOuterHTML */
        size_t hlen = 0;

        const char *html = (argc >= 2) ? JS_ToCStringLen(ctx, &hlen, argv[1]) : NULL;
        if (html) {
            if (magic == 3) {
                while (n->first_child) {
                    bjs_node_detach(n->first_child);
                }

                if (hlen > 0) {
                    bjs_parse_html_into(js, n, html, hlen, 0);
                }

                js->dirty = 1;
            } else if (n->parent) {
                JsNode *frag = bjs_node_create(js, JSN_FRAGMENT, NULL);
                if (frag) {
                    if (hlen > 0) {
                        bjs_parse_html_into(js, frag, html, hlen, 0);
                    }

                    bjs_node_insert_before(n->parent, frag, n);
                    bjs_node_detach(n);
                    js->dirty = 1;
                }
            }

            JS_FreeCString(ctx, html);
        }

        return JS_UNDEFINED;
    }

    return JS_UNDEFINED;
}

static JSValue n_http_fetch(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    BrowserJs *js = (BrowserJs *)JS_GetContextOpaque(ctx);
    const char *url = NULL, *method = NULL, *body = NULL;
    size_t body_len = 0;
    char resolved[BNET_MAX_URL];
    FetchOpts fopts;
    BjsFetchCancel cancel;
    FetchResult *fr;
    JSValue obj;
    double t0;
    (void)this_val;

    if (argc < 1) {
        return JS_NULL;
    }

    url = JS_ToCString(ctx, argv[0]);

    if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
        method = JS_ToCString(ctx, argv[1]);
    }

    if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        body = JS_ToCStringLen(ctx, &body_len, argv[2]);
    }

    bnet_resolve_rel_url(js->page_url, url ? url : "", resolved, sizeof(resolved));
    memset(&fopts, 0, sizeof(fopts));
    fopts.method = (method && method[0]) ? method : "GET";
    fopts.post_body = body;
    fopts.post_len = body_len;
    fopts.ca_path = js->ca_path_buf[0] ? js->ca_path_buf : NULL;
    fopts.tls_flags = js->opts.tls_flags;
    fopts.insecure_origin = js->insecure_origin_buf[0] ? js->insecure_origin_buf : NULL;
    fopts.max_body = 1024 * 1024;
    fopts.no_meta_refresh = 1;
    cancel.deadline_ms = bnet_now_ms() + BJS_FETCH_TIMEOUT_MS;
    fopts.is_canceled = bjs_fetch_is_canceled;
    fopts.cancel_ctx = &cancel;
    t0 = bjs_now_ms(js);
    fr = bnet_fetch(resolved, &fopts);
    {
        double el = bjs_now_ms(js) - t0;
        if (el > 0.0) {
            if (js->script_deadline_ms > 0.0) {
                js->script_deadline_ms += el;
            }

            if (js->page_deadline_ms > 0.0) {
                js->page_deadline_ms += el;
            }
        }
    }

    if (url) {
        JS_FreeCString(ctx, url);
    }

    if (method) {
        JS_FreeCString(ctx, method);
    }

    if (body) {
        JS_FreeCString(ctx, body);
    }

    obj = JS_NewObject(ctx);

    if (!fr) {
        JS_SetPropertyStr(ctx, obj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, obj, "status", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, obj, "url", JS_NewString(ctx, resolved));
        JS_SetPropertyStr(ctx, obj, "headers", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, obj, "body", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, obj, "error", JS_NewString(ctx, "fetch failed"));
        return obj;
    }

    JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, fr->ok != 0));
    JS_SetPropertyStr(ctx, obj, "status", JS_NewInt32(ctx, fr->http_status));
    JS_SetPropertyStr(ctx, obj, "url",
                      JS_NewString(ctx, fr->final_url[0] ? fr->final_url : resolved));
    JS_SetPropertyStr(ctx, obj, "headers",
                      JS_NewStringLen(ctx, fr->headers ? fr->headers : "", fr->headers_len));
    JS_SetPropertyStr(ctx, obj, "body",
                      JS_NewStringLen(ctx, fr->body ? fr->body : "", fr->body_len));
    JS_SetPropertyStr(ctx, obj, "error", JS_NewString(ctx, fr->error));
    bnet_free_result(fr);
    return obj;
}

static JSValue n_ls_op(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    BrowserJs *js = (BrowserJs *)JS_GetContextOpaque(ctx);
    int op = 0, i;
    BjsLsOrigin *o;
    (void)this_val;

    if (argc < 1) {
        return JS_NULL;
    }

    JS_ToInt32(ctx, &op, argv[0]);

    if (op == 0) {
        const char *k = (argc >= 2) ? JS_ToCString(ctx, argv[1]) : NULL;
        JSValue res = JS_NULL;

        o = bjs_ls_get_origin(js->origin, 0);
        if (o && k) {
            for (i = 0; i < o->count; i++) {
                if (strcmp(o->items[i].key, k) == 0) {
                    res = JS_NewString(ctx, o->items[i].val);
                    break;
                }
            }
        }

        if (k) {
            JS_FreeCString(ctx, k);
        }

        return res;
    } else if (op == 1) {
        const char *k = (argc >= 2) ? JS_ToCString(ctx, argv[1]) : NULL;
        const char *v = (argc >= 3) ? JS_ToCString(ctx, argv[2]) : NULL;

        o = bjs_ls_get_origin(js->origin, 1);
        if (o && k && v) {
            size_t vl = strlen(v);
            if (vl > BJS_LS_MAX_VAL) {
                vl = BJS_LS_MAX_VAL;
            }

            for (i = 0; i < o->count; i++) {
                if (strcmp(o->items[i].key, k) == 0) {
                    free(o->items[i].val);
                    o->items[i].val = bjs_strndup(v, vl);
                    JS_FreeCString(ctx, k);
                    JS_FreeCString(ctx, v);
                    return JS_UNDEFINED;
                }
            }

            if (o->count < BJS_LS_MAX_ITEMS) {
                o->items[o->count].key = bjs_strdup(k);
                o->items[o->count].val = bjs_strndup(v, vl);
                o->count++;
            }
        }

        if (k) {
            JS_FreeCString(ctx, k);
        }

        if (v) {
            JS_FreeCString(ctx, v);
        }
    } else if (op == 2) {
        const char *k = (argc >= 2) ? JS_ToCString(ctx, argv[1]) : NULL;

        o = bjs_ls_get_origin(js->origin, 0);
        if (o && k) {
            for (i = 0; i < o->count; i++) {
                if (strcmp(o->items[i].key, k) == 0) {
                    free(o->items[i].key);
                    free(o->items[i].val);

                    if (i + 1 < o->count) {
                        memmove(&o->items[i], &o->items[i + 1],
                                (size_t)(o->count - i - 1) * sizeof(BjsLsItem));
                    }

                    o->count--;
                    break;
                }
            }
        }

        if (k) {
            JS_FreeCString(ctx, k);
        }
    } else if (op == 3) {
        o = bjs_ls_get_origin(js->origin, 0);
        if (o) {
            for (i = 0; i < o->count; i++) {
                free(o->items[i].key);
                free(o->items[i].val);
            }
            o->count = 0;
        }
    } else if (op == 4) {
        JSValue arr = JS_NewArray(ctx);

        o = bjs_ls_get_origin(js->origin, 0);
        if (o) {
            for (i = 0; i < o->count; i++) {
                JS_SetPropertyUint32(ctx, arr, (uint32_t)i, JS_NewString(ctx, o->items[i].key));
            }
        }

        return arr;
    }

    return JS_UNDEFINED;
}

static const JSCFunctionListEntry k_native_funcs[] = {
    JS_CFUNC_MAGIC_DEF("now", 0, n_env, 0),
    JS_CFUNC_MAGIC_DEF("pageUrl", 0, n_env, 1),
    JS_CFUNC_MAGIC_DEF("getTitle", 0, n_env, 2),
    JS_CFUNC_MAGIC_DEF("getCookie", 0, n_env, 3),
    JS_CFUNC_MAGIC_DEF("console", 2, n_env, 4),
    JS_CFUNC_MAGIC_DEF("reportError", 1, n_env, 5),
    JS_CFUNC_MAGIC_DEF("resolveUrl", 2, n_env, 6),
    JS_CFUNC_MAGIC_DEF("navigate", 1, n_env, 7),
    JS_CFUNC_MAGIC_DEF("setTitle", 1, n_env, 8),
    JS_CFUNC_MAGIC_DEF("setCookie", 1, n_env, 9),
    JS_CFUNC_MAGIC_DEF("docParts", 1, n_node, 0),
    JS_CFUNC_MAGIC_DEF("createNode", 2, n_node, 1),
    JS_CFUNC_MAGIC_DEF("byId", 1, n_node, 2),
    JS_CFUNC_MAGIC_DEF("nodeType", 1, n_node, 3),
    JS_CFUNC_MAGIC_DEF("nodeTag", 1, n_node, 4),
    JS_CFUNC_MAGIC_DEF("nodeRel", 2, n_node, 5),
    JS_CFUNC_MAGIC_DEF("nodeChildren", 1, n_node, 6),
    JS_CFUNC_MAGIC_DEF("appendChild", 2, n_node, 7),
    JS_CFUNC_MAGIC_DEF("insertBefore", 3, n_node, 8),
    JS_CFUNC_MAGIC_DEF("removeChild", 2, n_node, 9),
    JS_CFUNC_MAGIC_DEF("replaceChild", 3, n_node, 10),
    JS_CFUNC_MAGIC_DEF("cloneNode", 2, n_node, 11),
    JS_CFUNC_MAGIC_DEF("markListener", 1, n_node, 12),
    JS_CFUNC_MAGIC_DEF("getAttr", 2, n_attr, 0),
    JS_CFUNC_MAGIC_DEF("setAttr", 3, n_attr, 1),
    JS_CFUNC_MAGIC_DEF("removeAttr", 2, n_attr, 2),
    JS_CFUNC_MAGIC_DEF("hasAttr", 2, n_attr, 3),
    JS_CFUNC_MAGIC_DEF("getAttrs", 1, n_attr, 4),
    JS_CFUNC_MAGIC_DEF("getText", 1, n_html, 0),
    JS_CFUNC_MAGIC_DEF("setText", 2, n_html, 1),
    JS_CFUNC_MAGIC_DEF("getInnerHTML", 2, n_html, 2),
    JS_CFUNC_MAGIC_DEF("setInnerHTML", 2, n_html, 3),
    JS_CFUNC_MAGIC_DEF("setOuterHTML", 2, n_html, 4),
    JS_CFUNC_MAGIC_DEF("docWrite", 1, n_html, 5),
    JS_CFUNC_DEF("httpFetch", 3, n_http_fetch),
    JS_CFUNC_DEF("lsOp", 3, n_ls_op),
};

/* ============================================================================
 * Embedded JS Bootstrap (chunked < 4 KB each to avoid MSVC C2026)
 * ============================================================================ */

static const char *const k_bootstrap_chunks[] = {
    /* Chunk 1: Base64, URLSearchParams, URL, Event, CustomEvent, Storage */
    "(function(G, N) {\n'use strict';\n"
    "var B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';\n"
    "G.btoa = function(s) { s = String(s); var o = '', i = 0, n = s.length;\n"
    "  while (i < n) { var a = s.charCodeAt(i++) & 255;\n"
    "    if (i === n) { o += B64[a>>2] + B64[(a&3)<<4] + '=='; break; }\n"
    "    var b = s.charCodeAt(i++) & 255;\n"
    "    if (i === n) { o += B64[a>>2] + B64[((a&3)<<4)|(b>>4)] + B64[(b&15)<<2] + '='; break; }\n"
    "    var c = s.charCodeAt(i++) & 255;\n"
    "    o += B64[a>>2] + B64[((a&3)<<4)|(b>>4)] + B64[((b&15)<<2)|(c>>6)] + B64[c&63]; } return "
    "o; };\n"
    "G.atob = function(s) { s = String(s).replace(/[\\t\\n\\f\\r ]+/g, ''); var o = '', i = 0, n = "
    "s.length;\n"
    "  while (i < n) { var a = B64.indexOf(s[i++]), b = B64.indexOf(s[i++]),\n"
    "    c = i < n && s[i] !== '=' ? B64.indexOf(s[i]) : -1; i++;\n"
    "    var d = i < n && s[i] !== '=' ? B64.indexOf(s[i]) : -1; i++;\n"
    "    if (a < 0 || b < 0) break; o += String.fromCharCode((a<<2)|(b>>4));\n"
    "    if (c >= 0) o += String.fromCharCode(((b&15)<<4)|(c>>2));\n"
    "    if (d >= 0) o += String.fromCharCode(((c&3)<<6)|d); } return o; };\n"
    "function URLSearchParams(init) {\n"
    "  this._p = [];\n"
    "  if (typeof init === 'string') {\n"
    "    var s = init[0] === '?' ? init.slice(1) : init;\n"
    "    if (s) s.split('&').forEach(function(p) { if (!p) return; var eq = p.indexOf('=');\n"
    "      var k = eq >= 0 ? p.slice(0, eq) : p, v = eq >= 0 ? p.slice(eq + 1) : '';\n"
    "      try { k = decodeURIComponent(k.replace(/\\+/g, ' ')); } catch(e) {}\n"
    "      try { v = decodeURIComponent(v.replace(/\\+/g, ' ')); } catch(e) {} this._p.push([k, "
    "v]); }, this);\n"
    "  } else if (init instanceof URLSearchParams) init._p.forEach(function(x){ "
    "this._p.push([x[0], x[1]]); }, this);\n"
    "  else if (Array.isArray(init)) init.forEach(function(x){ this._p.push([String(x[0]), "
    "String(x[1])]); }, this);\n"
    "  else if (init && typeof init === 'object') Object.keys(init).forEach(function(k){ "
    "this._p.push([k, String(init[k])]); }, this);\n"
    "}\n"
    "URLSearchParams.prototype = { constructor: URLSearchParams,\n"
    "  append: function(k, v){ this._p.push([String(k), String(v)]); },\n"
    "  delete: function(k){ k = String(k); this._p = this._p.filter(function(x){ return x[0] !== "
    "k; }); },\n"
    "  get: function(k){ k = String(k); for (var i = 0; i < this._p.length; i++) if (this._p[i][0] "
    "=== k) return this._p[i][1]; return null; },\n"
    "  getAll: function(k){ k = String(k); return this._p.filter(function(x){ return x[0] === k; "
    "}).map(function(x){ return x[1]; }); },\n"
    "  has: function(k){ return this.get(k) !== null; },\n"
    "  set: function(k, v){ k = String(k); v = String(v); var f = false, o = [];\n"
    "    this._p.forEach(function(x){ if (x[0] === k) { if (!f) { o.push([k, v]); f = true; } } "
    "else o.push(x); });\n"
    "    if (!f) o.push([k, v]); this._p = o; },\n"
    "  forEach: function(cb, ctx){ this._p.forEach(function(x){ cb.call(ctx, x[1], x[0], this); }, "
    "this); },\n"
    "  entries: function(){ return this._p.slice()[Symbol.iterator](); },\n"
    "  keys: function(){ return this._p.map(function(x){ return x[0]; })[Symbol.iterator](); },\n"
    "  values: function(){ return this._p.map(function(x){ return x[1]; })[Symbol.iterator](); },\n"
    "  sort: function(){ this._p.sort(function(a,b){ return a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : "
    "0; }); },\n"
    "  toString: function(){ return this._p.map(function(x){ return encodeURIComponent(x[0]) + '=' "
    "+ encodeURIComponent(x[1]); }).join('&'); },\n"
    "  get size(){ return this._p.length; }\n"
    "};\nURLSearchParams.prototype[Symbol.iterator] = URLSearchParams.prototype.entries; "
    "G.URLSearchParams = URLSearchParams;\n"
    "function parseUrl(raw, base) {\n"
    "  var full = base !== undefined ? N.resolveUrl(String(base), String(raw)) : String(raw);\n"
    "  var m = "
    "/^([a-zA-Z][a-zA-Z0-9+.-]*:)(?:\\/\\/([^\\/?#]*))?([^?#]*)(\\?[^#]*)?(#.*)?$/.exec(full);\n"
    "  if (!m) return { href: full, protocol: '', username: '', password: '', host: '', hostname: "
    "'', port: '', pathname: full, search: '', hash: '', origin: 'null' };\n"
    "  var pr = m[1].toLowerCase(), au = m[2] || '', u = '', pw = '', hp = au, at = "
    "au.lastIndexOf('@');\n"
    "  if (at >= 0) { var ui = au.slice(0, at), co = ui.indexOf(':'); u = co >= 0 ? ui.slice(0, "
    "co) : ui; pw = co >= 0 ? ui.slice(co + 1) : ''; hp = au.slice(at + 1); }\n"
    "  var hn = hp, po = '', cp = hp.lastIndexOf(':');\n"
    "  if (cp >= 0 && hp.indexOf(']') < cp) { hn = hp.slice(0, cp); po = hp.slice(cp + 1); }\n"
    "  if ((pr === 'http:' && po === '80') || (pr === 'https:' && po === '443')) po = '';\n"
    "  hn = hn.toLowerCase(); var ho = po ? hn + ':' + po : hn, pa = m[3] || (ho ? '/' : ''), se = "
    "m[4] || '', ha = m[5] || '';\n"
    "  var or = (pr === 'http:' || pr === 'https:') ? (pr + '//' + ho) : 'null';\n"
    "  var hr = pr + (m[2] !== undefined ? '//' + (u ? u + (pw ? ':' + pw : '') + '@' : '') + ho : "
    "'') + pa + se + ha;\n"
    "  return { href: hr, protocol: pr, username: u, password: pw, host: ho, hostname: hn, port: "
    "po, pathname: pa, search: se, hash: ha, origin: or };\n"
    "}\n"
    "function URL(inp, base) { var p = parseUrl(inp, base);\n"
    "  this.protocol = p.protocol; this.username = p.username; this.password = p.password; "
    "this.hostname = p.hostname;\n"
    "  this.port = p.port; this.pathname = p.pathname; this.hash = p.hash; this.searchParams = new "
    "URLSearchParams(p.search); }\n"
    "Object.defineProperties(URL.prototype, {\n"
    "  host: { get: function(){ return this.port ? this.hostname + ':' + this.port : "
    "this.hostname; }, set: function(v){ var c = String(v).indexOf(':'); this.hostname = c>=0 ? "
    "v.slice(0,c) : String(v); this.port = c>=0 ? v.slice(c+1) : ''; } },\n"
    "  origin: { get: function(){ return (this.protocol === 'http:' || this.protocol === 'https:') "
    "? (this.protocol + '//' + this.host) : 'null'; } },\n"
    "  search: { get: function(){ var s = this.searchParams.toString(); return s ? '?' + s : ''; "
    "}, set: function(v){ this.searchParams = new URLSearchParams(String(v)); } },\n"
    "  href: { get: function(){ return this.protocol + '//' + (this.username ? this.username + "
    "(this.password ? ':' + this.password : '') + '@' : '') + this.host + this.pathname + "
    "this.search + this.hash; },\n"
    "          set: function(v){ var p = parseUrl(v); this.protocol=p.protocol; "
    "this.hostname=p.hostname; this.port=p.port; this.pathname=p.pathname; this.hash=p.hash; "
    "this.searchParams=new URLSearchParams(p.search); } }\n"
    "});\nURL.prototype.toString = URL.prototype.toJSON = function(){ return this.href; }; G.URL = "
    "URL;\n"
    "function Event(t, i) { i = i || {}; this.type = String(t); this.bubbles = !!i.bubbles; "
    "this.cancelable = !!i.cancelable;\n"
    "  this.target = this.currentTarget = null; this.defaultPrevented = this._stopProp = "
    "this._stopImm = false; this.timeStamp = N.now(); }\n"
    "Event.prototype.preventDefault = function(){ if (this.cancelable) this.defaultPrevented = "
    "true; };\n"
    "Event.prototype.stopPropagation = function(){ this._stopProp = true; };\n"
    "Event.prototype.stopImmediatePropagation = function(){ this._stopProp = this._stopImm = true; "
    "};\n"
    "function CustomEvent(t, i) { Event.call(this, t, i); this.detail = (i && 'detail' in i) ? "
    "i.detail : null; }\n"
    "CustomEvent.prototype = Object.create(Event.prototype); CustomEvent.prototype.constructor = "
    "CustomEvent;\n"
    "G.Event = Event; G.CustomEvent = CustomEvent; G.MouseEvent = G.KeyboardEvent = G.UIEvent = "
    "G.FocusEvent = G.InputEvent = Event;\n"
    "function mkStore(pers) { var mem = new Map(), api = {\n"
    "  getItem: function(k){ k = String(k); return pers ? N.lsOp(0, k) : (mem.has(k) ? mem.get(k) "
    ": null); },\n"
    "  setItem: function(k, v){ k = String(k); v = String(v); if (pers) N.lsOp(1, k, v); else "
    "mem.set(k, v); },\n"
    "  removeItem: function(k){ k = String(k); if (pers) N.lsOp(2, k); else mem.delete(k); },\n"
    "  clear: function(){ if (pers) N.lsOp(3); else mem.clear(); },\n"
    "  key: function(i){ var ks = pers ? N.lsOp(4) : Array.from(mem.keys()); return (i >= 0 && i < "
    "ks.length) ? ks[i] : null; },\n"
    "  get length(){ return pers ? N.lsOp(4).length : mem.size; } };\n"
    "  return new Proxy(api, { get: function(t, p){ if (p in t) return typeof t[p] === 'function' "
    "? t[p].bind(t) : t[p]; if (typeof p === 'string') { var v = t.getItem(p); return v === null ? "
    "undefined : v; } },\n"
    "    set: function(t, p, v){ if (typeof p === 'string' && !(p in t)) { t.setItem(p, v); return "
    "true; } return false; },\n"
    "    deleteProperty: function(t, p){ if (typeof p === 'string') t.removeItem(p); return true; "
    "} }); }\n"
    "G.localStorage = mkStore(true); G.sessionStorage = mkStore(false);\n",

    /* Chunk 2: style proxy, classList, CSS selector matcher */
    "function toKebab(p) { return p === 'cssFloat' ? 'float' : (p.indexOf('--') === 0 ? p : "
    "p.replace(/[A-Z]/g, function(m){ return '-' + m.toLowerCase(); })); }\n"
    "function pStyle(s) { var m = new Map(); if (s) s.split(';').forEach(function(x){ var i = "
    "x.indexOf(':'); if (i > 0) { var k = x.slice(0,i).trim().toLowerCase(), v = "
    "x.slice(i+1).trim(); if (k && v) m.set(k, v); } }); return m; }\n"
    "function sStyle(m) { var a = []; m.forEach(function(v, k){ a.push(k + ': ' + v); }); return "
    "a.join('; '); }\n"
    "function mkStyle(nid, ro) { var b = {\n"
    "  getPropertyValue: function(p){ return pStyle(N.getAttr(nid, "
    "'style')).get(toKebab(String(p))) || ''; },\n"
    "  setProperty: function(p, v){ if (ro) return; var m = pStyle(N.getAttr(nid, 'style')), k = "
    "toKebab(String(p)); if (v === '' || v == null) m.delete(k); else m.set(k, String(v)); "
    "N.setAttr(nid, 'style', sStyle(m)); },\n"
    "  removeProperty: function(p){ if (ro) return ''; var m = pStyle(N.getAttr(nid, 'style')), k "
    "= toKebab(String(p)), o = m.get(k) || ''; m.delete(k); N.setAttr(nid, 'style', sStyle(m)); "
    "return o; } };\n"
    "  return new Proxy(b, { get: function(t, p){ return p === 'cssText' ? (N.getAttr(nid, "
    "'style') || '') : (p in t) ? t[p] : (typeof p === 'string' ? t.getPropertyValue(p) : "
    "undefined); },\n"
    "    set: function(t, p, v){ if (!ro) { if (p === 'cssText') N.setAttr(nid, 'style', String(v "
    "|| '')); else if (typeof p === 'string') t.setProperty(p, v); } return true; } }); }\n"
    "function mkClassList(nid) {\n"
    "  function ls(){ var s = N.getAttr(nid, 'class') || ''; return s.trim() ? "
    "s.trim().split(/\\s+/) : []; }\n"
    "  function sv(a){ N.setAttr(nid, 'class', a.join(' ')); }\n"
    "  return { get length(){ return ls().length; }, get value(){ return N.getAttr(nid, 'class') "
    "|| ''; }, set value(v){ N.setAttr(nid, 'class', String(v)); },\n"
    "    item: function(i){ var a = ls(); return (i >= 0 && i < a.length) ? a[i] : null; }, "
    "contains: function(c){ return ls().indexOf(String(c)) >= 0; },\n"
    "    add: function(){ var a = ls(); for (var i = 0; i < arguments.length; i++) { var c = "
    "String(arguments[i]); if (c && a.indexOf(c) < 0) a.push(c); } sv(a); },\n"
    "    remove: function(){ var r = {}; for (var i = 0; i < arguments.length; i++) "
    "r[String(arguments[i])] = 1; sv(ls().filter(function(x){ return !r[x]; })); },\n"
    "    toggle: function(c, f){ c = String(c); var a = ls(), i = a.indexOf(c); if (f === true || "
    "(f === undefined && i < 0)) { if (i < 0) { a.push(c); sv(a); } return true; } if (i >= 0) { "
    "a.splice(i, 1); sv(a); } return false; },\n"
    "    replace: function(o, n){ var a = ls(), i = a.indexOf(String(o)); if (i < 0) return false; "
    "a[i] = String(n); sv(a); return true; },\n"
    "    toString: function(){ return N.getAttr(nid, 'class') || ''; } }; }\n"
    "function splitTop(sel, sep) { var o = [], cur = '', br = 0, pa = 0, q = '';\n"
    "  for (var i = 0; i < sel.length; i++) { var c = sel[i];\n"
    "    if (q) { cur += c; if (c === q && sel[i-1] !== '\\\\') q = ''; continue; }\n"
    "    if (c === '\"' || c === '\\'') { q = c; cur += c; continue; }\n"
    "    if (c === '[') br++; else if (c === ']') br--; else if (c === '(') pa++; else if (c === "
    "')') pa--;\n"
    "    if (c === sep && !br && !pa) { o.push(cur.trim()); cur = ''; } else cur += c; }\n"
    "  if (cur.trim()) o.push(cur.trim()); return o; }\n"
    "function parseCpx(sel) { var pts = [], cur = '', cb = null, br = 0, pa = 0, q = '', sp = "
    "false;\n"
    "  for (var i = 0; i < sel.length; i++) { var c = sel[i];\n"
    "    if (q) { cur += c; if (c === q && sel[i-1] !== '\\\\') q = ''; continue; }\n"
    "    if (c === '\"' || c === '\\'') { q = c; cur += c; sp = false; continue; }\n"
    "    if (c === '[') { br++; cur += c; sp = false; continue; } if (c === ']') { br--; cur += c; "
    "continue; }\n"
    "    if (c === '(') { pa++; cur += c; sp = false; continue; } if (c === ')') { pa--; cur += c; "
    "continue; }\n"
    "    if (!br && !pa) { if (c === '>' || c === '+' || c === '~') { if (cur) { "
    "pts.push({s:cur,c:cb}); cur = ''; } cb = c; sp = false; continue; }\n"
    "      if (/\\s/.test(c)) { if (cur) sp = true; continue; } if (sp) { pts.push({s:cur,c:cb}); "
    "cur = ''; cb = ' '; sp = false; } }\n"
    "    cur += c; } if (cur) pts.push({s:cur,c:cb}); return pts; }\n"
    "function matchCmp(el, s) { if (!el || el.nodeType !== 1) return false; var i = 0, n = "
    "s.length;\n"
    "  function rd(){ var st = i; while (i < n && /[a-zA-Z0-9_-]/.test(s[i])) i++; return "
    "s.slice(st, i); }\n"
    "  if (i < n && (s[i] === '*' || /[a-zA-Z]/.test(s[i]))) { if (s[i] === '*') i++; else if "
    "(N.nodeTag(el._nid) !== rd().toLowerCase()) return false; }\n"
    "  while (i < n) { var c = s[i];\n"
    "    if (c === '#') { i++; if (N.getAttr(el._nid, 'id') !== rd()) return false; }\n"
    "    else if (c === '.') { i++; var cl = rd(), ca = N.getAttr(el._nid, 'class'); if (!ca || (' "
    "' + ca.replace(/\\s+/g, ' ') + ' ').indexOf(' ' + cl + ' ') < 0) return false; }\n"
    "    else if (c === '[') { i++; while (i < n && s[i] === ' ') i++; var an = rd(); while (i < n "
    "&& s[i] === ' ') i++; var op = '', av = null;\n"
    "      if (i < n && s[i] !== ']') { if (s[i] === '=') { op = '='; i++; } else if (s[i+1] === "
    "'=') { op = s.slice(i, i+2); i += 2; }\n"
    "        while (i < n && s[i] === ' ') i++;\n"
    "        if (s[i] === '\"' || s[i] === '\\'') { var q = s[i++], s2 = i; while (i < n && s[i] "
    "!== q) i++; av = s.slice(s2, i); if (s[i] === q) i++; }\n"
    "        else { var s3 = i; while (i < n && s[i] !== ']' && s[i] !== ' ') i++; av = "
    "s.slice(s3, i); } }\n"
    "      while (i < n && s[i] !== ']') i++; if (s[i] === ']') i++; var act = N.getAttr(el._nid, "
    "an); if (act === null) return false;\n"
    "      if ((op === '=' && act !== av) || (op === '^=' && (!av || act.indexOf(av) !== 0)) ||\n"
    "          (op === '$=' && (!av || act.slice(act.length - av.length) !== av)) || (op === '*=' "
    "&& (!av || act.indexOf(av) < 0)) ||\n"
    "          (op === '~=' && (' ' + act.replace(/\\s+/g, ' ') + ' ').indexOf(' ' + av + ' ') < "
    "0) ||\n"
    "          (op === '|=' && act !== av && act.indexOf(av + '-') !== 0)) return false;\n"
    "    } else if (c === ':') { i++; if (s[i] === ':') i++; var ps = rd().toLowerCase(), arg = "
    "null;\n"
    "      if (s[i] === '(') { var d = 1, s4 = ++i; while (i < n && d > 0) { if (s[i] === '(') "
    "d++; else if (s[i] === ')') d--; if (d > 0) i++; } arg = s.slice(s4, i); if (s[i] === ')') "
    "i++; }\n"
    "      if ((ps === 'first-child' && el.previousElementSibling) || (ps === 'last-child' && "
    "el.nextElementSibling) ||\n"
    "          (ps === 'empty' && el.childNodes.length) || (ps === 'checked' && "
    "!N.hasAttr(el._nid, 'checked')) ||\n"
    "          (ps === 'disabled' && !N.hasAttr(el._nid, 'disabled')) || (ps === 'not' && arg && "
    "matchSel(el, arg))) return false;\n"
    "    } else i++; } return true; }\n"
    "function matchPts(el, pts, idx) {\n"
    "  if (!matchCmp(el, pts[idx].s)) return false; if (idx === 0) return true; var cb = "
    "pts[idx].c;\n"
    "  if (cb === '>') return matchPts(el.parentElement, pts, idx - 1);\n"
    "  if (cb === ' ') { for (var p = el.parentElement; p; p = p.parentElement) if (matchPts(p, "
    "pts, idx - 1)) return true; return false; }\n"
    "  if (cb === '+') return matchPts(el.previousElementSibling, pts, idx - 1);\n"
    "  if (cb === '~') { for (var s = el.previousElementSibling; s; s = s.previousElementSibling) "
    "if (matchPts(s, pts, idx - 1)) return true; return false; }\n"
    "  return false; }\n"
    "function matchSel(el, sel) { if (!el || el.nodeType !== 1 || !sel) return false; var ls = "
    "splitTop(String(sel), ',');\n"
    "  for (var i = 0; i < ls.length; i++) { var p = parseCpx(ls[i]); if (p.length && matchPts(el, "
    "p, p.length - 1)) return true; } return false; }\n",

    /* Chunk 3: EventTarget, Node, Element */
    "var _wc = new Map();\n"
    "function wrap(nid) { if (nid == null || nid < 0) return null; var ex = _wc.get(nid); if (ex) "
    "return ex;\n"
    "  var t = N.nodeType(nid); if (!t) return null; var o = t === 1 ? new Element(nid) : (t === 9 "
    "? _docObj : new Node(nid)); _wc.set(nid, o); return o; }\n"
    "function ET(proto) {\n"
    "  proto.addEventListener = function(type, fn, opts) { if (typeof fn !== 'function') return; "
    "type = String(type).toLowerCase();\n"
    "    if (!this._ev) this._ev = {}; if (!this._ev[type]) this._ev[type] = [];\n"
    "    for (var i = 0; i < this._ev[type].length; i++) if (this._ev[type][i].fn === fn) return;\n"
    "    this._ev[type].push({ fn: fn, once: !!(opts && typeof opts === 'object' && opts.once) "
    "});\n"
    "    if (this._nid > 0 && this.nodeType === 1) N.markListener(this._nid); };\n"
    "  proto.removeEventListener = function(type, fn) { if (!this._ev) return; type = "
    "String(type).toLowerCase();\n"
    "    if (this._ev[type]) this._ev[type] = this._ev[type].filter(function(x){ return x.fn !== "
    "fn; }); };\n"
    "  proto.dispatchEvent = function(ev, fb) { if (!ev || !ev.type) return true; var type = "
    "String(ev.type).toLowerCase(); ev.target = this;\n"
    "    var path = [this]; if (ev.bubbles) { for (var p = this.parentNode; p; p = p.parentNode) "
    "path.push(p); if (this !== G) path.push(G); }\n"
    "    for (var pi = 0; pi < path.length && !ev._stopProp; pi++) { var cur = path[pi]; "
    "ev.currentTarget = cur;\n"
    "      if (cur._ev && cur._ev[type]) { var ls = cur._ev[type].slice();\n"
    "        for (var i = 0; i < ls.length && !ev._stopImm; i++) { if (ls[i].once) "
    "cur.removeEventListener(type, ls[i].fn);\n"
    "          try { ls[i].fn.call(cur, ev); } catch(e) { N.reportError(String(e && e.stack ? "
    "e.stack : e)); } } }\n"
    "      if (!ev._stopImm) { var pn = '_on' + type;\n"
    "        if (typeof cur[pn] === 'function') { try { if (cur[pn].call(cur, ev) === false) "
    "ev.preventDefault(); } catch(e) { N.reportError(String(e && e.stack ? e.stack : e)); } }\n"
    "        else if (cur.nodeType === 1) { var code = N.getAttr(cur._nid, 'on' + type) || (cur "
    "=== this ? fb : null);\n"
    "          if (code) { try { if ((new Function('event', code)).call(cur, ev) === false) "
    "ev.preventDefault(); } catch(e) { N.reportError(String(e && e.stack ? e.stack : e)); } } } } "
    "}\n"
    "    return !ev.defaultPrevented; }; }\n"
    "function Node(nid) { this._nid = nid; }\n"
    "Node.ELEMENT_NODE = 1; Node.TEXT_NODE = 3; Node.COMMENT_NODE = 8; Node.DOCUMENT_NODE = 9; "
    "Node.DOCUMENT_FRAGMENT_NODE = 11; ET(Node.prototype);\n"
    "Object.defineProperties(Node.prototype, {\n"
    "  nodeType: { get: function(){ return N.nodeType(this._nid); } },\n"
    "  nodeName: { get: function(){ var t = N.nodeType(this._nid); return "
    "t===1?(N.nodeTag(this._nid)||'').toUpperCase():t===3?'#text':t===8?'#comment':t===9?'#"
    "document':t===11?'#document-fragment':''; } },\n"
    "  parentNode: { get: function(){ return wrap(N.nodeRel(this._nid, 0)); } },\n"
    "  parentElement: { get: function(){ var p = wrap(N.nodeRel(this._nid, 0)); return p && "
    "p.nodeType === 1 ? p : null; } },\n"
    "  childNodes: { get: function(){ return N.nodeChildren(this._nid).map(wrap); } },\n"
    "  children: { get: function(){ return N.nodeChildren(this._nid).map(wrap).filter(function(c){ "
    "return c && c.nodeType === 1; }); } },\n"
    "  firstChild: { get: function(){ return wrap(N.nodeRel(this._nid, 1)); } }, lastChild: { get: "
    "function(){ return wrap(N.nodeRel(this._nid, 2)); } },\n"
    "  previousSibling: { get: function(){ return wrap(N.nodeRel(this._nid, 3)); } }, nextSibling: "
    "{ get: function(){ return wrap(N.nodeRel(this._nid, 4)); } },\n"
    "  firstElementChild: { get: function(){ var c = this.firstChild; while (c && c.nodeType !== "
    "1) c = c.nextSibling; return c; } },\n"
    "  lastElementChild: { get: function(){ var c = this.lastChild; while (c && c.nodeType !== 1) "
    "c = c.previousSibling; return c; } },\n"
    "  previousElementSibling: { get: function(){ var c = this.previousSibling; while (c && "
    "c.nodeType !== 1) c = c.previousSibling; return c; } },\n"
    "  nextElementSibling: { get: function(){ var c = this.nextSibling; while (c && c.nodeType !== "
    "1) c = c.nextSibling; return c; } },\n"
    "  textContent: { get: function(){ return N.getText(this._nid); }, set: function(v){ "
    "N.setText(this._nid, v == null ? '' : String(v)); } },\n"
    "  nodeValue: { get: function(){ var t = this.nodeType; return (t===3||t===8) ? "
    "N.getText(this._nid) : null; }, set: function(v){ var t = this.nodeType; if (t===3||t===8) "
    "N.setText(this._nid, String(v)); } }\n"
    "});\n"
    "Node.prototype.appendChild = function(c){ if (c && c._nid >= 0) N.appendChild(this._nid, "
    "c._nid); return c; };\n"
    "Node.prototype.insertBefore = function(n, r){ if (n && n._nid >= 0) N.insertBefore(this._nid, "
    "n._nid, r && r._nid >= 0 ? r._nid : -1); return n; };\n"
    "Node.prototype.removeChild = function(c){ if (c && c._nid >= 0) N.removeChild(this._nid, "
    "c._nid); return c; };\n"
    "Node.prototype.replaceChild = function(n, o){ if (n && o) N.replaceChild(this._nid, n._nid, "
    "o._nid); return o; };\n"
    "Node.prototype.cloneNode = function(d){ return wrap(N.cloneNode(this._nid, !!d)); };\n"
    "Node.prototype.contains = function(o){ for (var c = o; c; c = c.parentNode) if (c === this) "
    "return true; return false; };\n"
    "Node.prototype.remove = function(){ var p = this.parentNode; if (p) p.removeChild(this); };\n"
    "Node.prototype.append = function(){ for (var i = 0; i < arguments.length; i++) { var a = "
    "arguments[i]; this.appendChild(a && typeof a === 'object' && a._nid >= 0 ? a : "
    "wrap(N.createNode(3, String(a)))); } };\n"
    "Node.prototype.prepend = function(){ var f = this.firstChild; for (var i = 0; i < "
    "arguments.length; i++) { var a = arguments[i]; this.insertBefore(a && typeof a === 'object' "
    "&& a._nid >= 0 ? a : wrap(N.createNode(3, String(a))), f); } };\n"
    "function collectEl(root, fn, one) { var out = [];\n"
    "  function wk(nid) { var ks = N.nodeChildren(nid); for (var i = 0; i < ks.length; i++) if "
    "(N.nodeType(ks[i]) === 1) {\n"
    "    var e = wrap(ks[i]); if (fn(e)) { out.push(e); if (one) return true; } if (wk(ks[i]) && "
    "one) return true; } return false; }\n"
    "  wk(root._nid); return one ? (out[0] || null) : out; }\n"
    "Node.prototype.getElementsByTagName = function(t){ var lt = String(t).toLowerCase(); return "
    "collectEl(this, function(e){ return lt === '*' || N.nodeTag(e._nid) === lt; }, false); };\n"
    "Node.prototype.getElementsByClassName = function(cl){ var nd = "
    "String(cl).trim().split(/\\s+/).filter(Boolean); if (!nd.length) return [];\n"
    "  return collectEl(this, function(e){ var ca = N.getAttr(e._nid, 'class'); if (!ca) return "
    "false; var pad = ' ' + ca.replace(/\\s+/g, ' ') + ' '; for (var i = 0; i < nd.length; i++) if "
    "(pad.indexOf(' ' + nd[i] + ' ') < 0) return false; return true; }, false); };\n"
    "Node.prototype.querySelector = function(s){ return collectEl(this, function(e){ return "
    "matchSel(e, s); }, true); };\n"
    "Node.prototype.querySelectorAll = function(s){ return collectEl(this, function(e){ return "
    "matchSel(e, s); }, false); };\n"
    "function Element(nid) { Node.call(this, nid); } Element.prototype = "
    "Object.create(Node.prototype); Element.prototype.constructor = Element;\n"
    "function rS(a){ return { get: function(){ return N.getAttr(this._nid, a) || ''; }, set: "
    "function(v){ N.setAttr(this._nid, a, String(v)); } }; }\n"
    "function rB(a){ return { get: function(){ return N.hasAttr(this._nid, a); }, set: "
    "function(v){ if (v) N.setAttr(this._nid, a, ''); else N.removeAttr(this._nid, a); } }; }\n"
    "Object.defineProperties(Element.prototype, {\n"
    "  tagName: { get: function(){ return (N.nodeTag(this._nid) || '').toUpperCase(); } },\n"
    "  id: rS('id'), className: rS('class'), href: rS('href'), src: rS('src'), value: rS('value'), "
    "name: rS('name'), type: rS('type'), placeholder: rS('placeholder'), title: rS('title'),\n"
    "  checked: rB('checked'), disabled: rB('disabled'), hidden: rB('hidden'),\n"
    "  innerHTML: { get: function(){ return N.getInnerHTML(this._nid, false); }, set: function(v){ "
    "N.setInnerHTML(this._nid, v == null ? '' : String(v)); } },\n"
    "  outerHTML: { get: function(){ return N.getInnerHTML(this._nid, true); }, set: function(v){ "
    "N.setOuterHTML(this._nid, v == null ? '' : String(v)); } },\n"
    "  innerText: { get: function(){ return N.getText(this._nid); }, set: function(v){ "
    "N.setText(this._nid, v == null ? '' : String(v)); } },\n"
    "  classList: { get: function(){ return this._cl || (this._cl = mkClassList(this._nid)); } },\n"
    "  style: { get: function(){ return this._st || (this._st = mkStyle(this._nid, false)); } },\n"
    "  onclick: { get: function(){ return this._onclick || null; }, set: function(fn){ "
    "this._onclick = typeof fn === 'function' ? fn : null; if (this._onclick) "
    "N.markListener(this._nid); } },\n"
    "  dataset: { get: function(){ var nid = this._nid; return new Proxy({}, {\n"
    "    get: function(_, p){ if (typeof p !== 'string') return undefined; var v = N.getAttr(nid, "
    "'data-' + toKebab(p)); return v === null ? undefined : v; },\n"
    "    set: function(_, p, v){ if (typeof p === 'string') N.setAttr(nid, 'data-' + toKebab(p), "
    "String(v)); return true; },\n"
    "    deleteProperty: function(_, p){ if (typeof p === 'string') N.removeAttr(nid, 'data-' + "
    "toKebab(p)); return true; } }); } }\n"
    "});\n"
    "Element.prototype.getAttribute = function(k){ return N.getAttr(this._nid, String(k)); };\n"
    "Element.prototype.setAttribute = function(k, v){ N.setAttr(this._nid, String(k), String(v)); "
    "};\n"
    "Element.prototype.removeAttribute = function(k){ N.removeAttr(this._nid, String(k)); };\n"
    "Element.prototype.hasAttribute = function(k){ return N.hasAttr(this._nid, String(k)); };\n"
    "Element.prototype.matches = function(s){ return matchSel(this, s); };\n"
    "Element.prototype.closest = function(s){ for (var c = this; c && c.nodeType === 1; c = "
    "c.parentElement) if (matchSel(c, s)) return c; return null; };\n"
    "Element.prototype.click = function(){ this.dispatchEvent(new Event('click', { bubbles: true, "
    "cancelable: true })); };\n"
    "Element.prototype.focus = Element.prototype.blur = function(){};\n"
    "Element.prototype.getBoundingClientRect = function(){ return { x:0, y:0, width:100, "
    "height:20, top:0, left:0, right:100, bottom:20 }; };\n"
    "Element.prototype.insertAdjacentHTML = function(pos, html) { var tmp = wrap(N.createNode(1, "
    "'div')); tmp.innerHTML = String(html); var p = this.parentNode, pl = "
    "String(pos).toLowerCase();\n"
    "  while (tmp.firstChild) { var c = tmp.firstChild; if (pl === 'beforebegin' && p) "
    "p.insertBefore(c, this); else if (pl === 'afterbegin') this.insertBefore(c, "
    "this.firstChild);\n"
    "    else if (pl === 'beforeend') this.appendChild(c); else if (pl === 'afterend' && p) "
    "p.insertBefore(c, this.nextSibling); else break; } };\n"
    "G.Node = Node; G.Element = Element; G.HTMLElement = Element;\n",

    /* Chunk 4: Document, window, navigator, location, history, timers, fetch, XHR, C hooks */
    "var _curUrl = N.pageUrl();\n"
    "var _loc = { get href(){ return parseUrl(_curUrl).href; }, set href(v){ "
    "N.navigate(String(v)); },\n"
    "  get protocol(){ return parseUrl(_curUrl).protocol; }, get host(){ return "
    "parseUrl(_curUrl).host; },\n"
    "  get hostname(){ return parseUrl(_curUrl).hostname; }, get port(){ return "
    "parseUrl(_curUrl).port; },\n"
    "  get pathname(){ return parseUrl(_curUrl).pathname; }, get search(){ return "
    "parseUrl(_curUrl).search; },\n"
    "  get hash(){ return parseUrl(_curUrl).hash; }, get origin(){ return "
    "parseUrl(_curUrl).origin; },\n"
    "  assign: function(u){ N.navigate(String(u)); }, replace: function(u){ N.navigate(String(u)); "
    "},\n"
    "  reload: function(){ N.navigate(_curUrl); }, toString: function(){ return this.href; } };\n"
    "var _docObj = Object.create(Node.prototype); _docObj._nid = N.docParts(0);\n"
    "_docObj.readyState = 'loading'; _docObj.compatMode = 'CSS1Compat'; _docObj.characterSet = "
    "_docObj.charset = 'UTF-8';\n"
    "Object.defineProperties(_docObj, {\n"
    "  title: { get: function(){ return N.getTitle(); }, set: function(v){ N.setTitle(String(v)); "
    "} },\n"
    "  URL: { get: function(){ return _loc.href; } }, documentURI: { get: function(){ return "
    "_loc.href; } },\n"
    "  location: { get: function(){ return _loc; }, set: function(v){ N.navigate(String(v)); } },\n"
    "  cookie: { get: function(){ return N.getCookie(); }, set: function(v){ "
    "N.setCookie(String(v)); } },\n"
    "  documentElement: { get: function(){ return wrap(N.docParts(1)); } }, head: { get: "
    "function(){ return wrap(N.docParts(2)); } }, body: { get: function(){ return "
    "wrap(N.docParts(3)); } }\n"
    "});\n"
    "_docObj.getElementById = function(id){ return wrap(N.byId(String(id))); };\n"
    "_docObj.getElementsByName = function(nm){ return this.querySelectorAll('[name=\"' + "
    "String(nm).replace(/\"/g, '') + '\"]'); };\n"
    "_docObj.createElement = function(t){ return wrap(N.createNode(1, String(t))); };\n"
    "_docObj.createElementNS = function(ns, t){ return wrap(N.createNode(1, String(t))); };\n"
    "_docObj.createTextNode = function(t){ return wrap(N.createNode(3, String(t))); };\n"
    "_docObj.createComment = function(t){ return wrap(N.createNode(8, String(t))); };\n"
    "_docObj.createDocumentFragment = function(){ return wrap(N.createNode(11, '')); };\n"
    "_docObj.write = function(){ var s = ''; for (var i = 0; i < arguments.length; i++) s += "
    "String(arguments[i]); N.docWrite(s); };\n"
    "_docObj.writeln = function(){ var s = ''; for (var i = 0; i < arguments.length; i++) s += "
    "String(arguments[i]); N.docWrite(s + '\\n'); };\n"
    "_wc.set(_docObj._nid, _docObj); G.document = _docObj; G.Document = function Document(){};\n"
    "G.window = G.self = G.top = G.parent = G; G.location = _loc;\n"
    "G.navigator = { userAgent: '" BNET_USER_AGENT
    "', language: 'en-US', languages: ['en-US', 'en'], platform: 'PetraOS x86_64', cookieEnabled: "
    "true, onLine: true };\n"
    "G.history = { length: 1, state: null, back: function(){}, forward: function(){}, go: "
    "function(){},\n"
    "  pushState: function(s, t, u){ this.state = s; this.length++; if (u) _curUrl = "
    "N.resolveUrl(_curUrl, String(u)); },\n"
    "  replaceState: function(s, t, u){ this.state = s; if (u) _curUrl = N.resolveUrl(_curUrl, "
    "String(u)); } };\n"
    "function fmtA(a){ if (typeof a === 'string') return a; if (a === null) return 'null'; if (a "
    "=== undefined) return 'undefined'; if (typeof a === 'object') { try { return "
    "JSON.stringify(a); } catch(e) {} } return String(a); }\n"
    "function mkL(l){ return function(){ var s = []; for (var i = 0; i < arguments.length; i++) "
    "s.push(fmtA(arguments[i])); N.console(l, s.join(' ')); }; }\n"
    "G.console = { log: mkL('log'), info: mkL('info'), warn: mkL('warn'), error: mkL('error'), "
    "debug: mkL('debug') };\n"
    "G.performance = { now: function(){ return N.now(); }, timeOrigin: Date.now() };\n"
    "G.getComputedStyle = function(el){ return mkStyle(el && el._nid >= 0 ? el._nid : -1, true); "
    "};\n"
    "G.innerWidth = G.outerWidth = 1024; G.innerHeight = G.outerHeight = 768; G.devicePixelRatio = "
    "1; G.scrollX = G.scrollY = G.pageXOffset = G.pageYOffset = 0;\n"
    "G.screen = { width: 1024, height: 768, availWidth: 1024, availHeight: 768, colorDepth: 24, "
    "pixelDepth: 24 };\n"
    "G.scrollTo = G.scroll = G.scrollBy = function(){}; G.alert = function(m){ "
    "G.console.log('[alert]', m); }; G.confirm = function(){ return true; }; G.prompt = "
    "function(m, d){ return d || ''; };\n"
    "G.matchMedia = function(q){ var s = String(q||''), m = false;\n"
    "  var mw = /\\(\\s*min-width\\s*:\\s*(\\d+)px\\s*\\)/i.exec(s), xw = "
    "/\\(\\s*max-width\\s*:\\s*(\\d+)px\\s*\\)/i.exec(s);\n"
    "  if (mw || xw) { m = (!mw || G.innerWidth >= Number(mw[1])) && (!xw || G.innerWidth <= "
    "Number(xw[1])); }\n"
    "  else if (/prefers-color-scheme\\s*:\\s*light/i.test(s)) m = true;\n"
    "  return { matches: m, media: s, addListener: function(){}, removeListener: function(){}, "
    "addEventListener: function(){}, removeEventListener: function(){} }; };\n"
    "ET(G);\n"
    "var _timers = [], _nextTid = 1;\n"
    "function addT(fn, ms, isInt, isRaf, args) { var d = Number(ms); if (!(d >= 0)) d = 0; var id "
    "= _nextTid++; _timers.push({ id: id, fn: fn, delay: d, due: N.now() + d, isInt: isInt, isRaf: "
    "isRaf, args: args, ranImm: false }); return id; }\n"
    "function clrT(id) { id = Number(id); _timers = _timers.filter(function(t){ return t.id !== "
    "id; }); }\n"
    "G.setTimeout = function(fn, ms){ return addT(fn, ms, false, false, "
    "Array.prototype.slice.call(arguments, 2)); }; G.clearTimeout = clrT;\n"
    "G.setInterval = function(fn, ms){ return addT(fn, ms, true, false, "
    "Array.prototype.slice.call(arguments, 2)); }; G.clearInterval = clrT;\n"
    "G.requestAnimationFrame = function(fn){ return addT(fn, 16, false, true, []); }; "
    "G.cancelAnimationFrame = clrT;\n"
    "G.queueMicrotask = function(fn){ Promise.resolve().then(fn); };\n"
    "G.__bjsRunNextTimer = function(imm) { var now = N.now(), best = -1;\n"
    "  for (var i = 0; i < _timers.length; i++) { var t = _timers[i]; if (((t.due <= now) || (imm "
    "&& t.delay <= 50 && !(t.isInt && t.ranImm))) && (best < 0 || t.due < _timers[best].due)) best "
    "= i; }\n"
    "  if (best < 0) return false; var it = _timers[best];\n"
    "  if (it.isInt) { it.ranImm = true; it.due = now + (it.delay > 10 ? it.delay : 10); } else "
    "_timers.splice(best, 1);\n"
    "  if (typeof it.fn === 'function') { if (it.isRaf) it.fn.call(G, N.now()); else "
    "it.fn.apply(G, it.args); } else if (typeof it.fn === 'string') (0, eval)(it.fn); return true; "
    "};\n"
    "function pHdrs(raw) { var map = new Map(); if (raw) "
    "raw.split(/\\r?\\n/).forEach(function(ln){ var c = ln.indexOf(':'); if (c > 0) "
    "map.set(ln.slice(0,c).trim().toLowerCase(), ln.slice(c+1).trim()); });\n"
    "  return { get: function(k){ var v = map.get(String(k).toLowerCase()); return v === undefined "
    "? null : v; }, has: function(k){ return map.has(String(k).toLowerCase()); }, forEach: "
    "function(cb, ctx){ map.forEach(function(v, k){ cb.call(ctx, v, k, this); }); } }; }\n"
    "function stTxt(s){ return ({200:'OK',201:'Created',204:'No Content',301:'Moved "
    "Permanently',302:'Found',304:'Not Modified',400:'Bad "
    "Request',401:'Unauthorized',403:'Forbidden',404:'Not Found',500:'Internal Server Error'})[s] "
    "|| ''; }\n"
    "G.fetch = function(inp, opts) { opts = opts || {}; var url = (inp && typeof inp === 'object' "
    "&& inp.url) ? inp.url : String(inp);\n"
    "  var r = N.httpFetch(url, opts.method ? String(opts.method).toUpperCase() : 'GET', opts.body "
    "!= null ? String(opts.body) : null);\n"
    "  if (!r || (!r.ok && r.status === 0)) return Promise.reject(new Error((r && r.error) || "
    "'NetworkError'));\n"
    "  return Promise.resolve({ ok: r.status >= 200 && r.status < 300, status: r.status, "
    "statusText: stTxt(r.status), url: r.url, headers: pHdrs(r.headers), text: function(){ return "
    "Promise.resolve(r.body); }, json: function(){ return Promise.resolve().then(function(){ "
    "return JSON.parse(r.body); }); } }); };\n"
    "function XMLHttpRequest() { this.readyState = 0; this.status = 0; this.statusText = ''; "
    "this.responseText = this.response = this._rawHdrs = ''; this._m = 'GET'; this._u = ''; "
    "this._h = {}; this.onload = this.onerror = this.onreadystatechange = null; }\n"
    "ET(XMLHttpRequest.prototype); XMLHttpRequest.prototype.open = function(m, u){ this._m = "
    "String(m||'GET').toUpperCase(); this._u = String(u||''); this.readyState = 1; };\n"
    "XMLHttpRequest.prototype.setRequestHeader = function(k, v){ this._h[String(k)] = String(v); "
    "};\n"
    "XMLHttpRequest.prototype.getResponseHeader = function(k){ return pHdrs(this._rawHdrs).get(k); "
    "};\n"
    "XMLHttpRequest.prototype.getAllResponseHeaders = function(){ return this._rawHdrs; };\n"
    "XMLHttpRequest.prototype.send = function(body) { var r = N.httpFetch(this._u, this._m, body "
    "!= null ? String(body) : null); this.readyState = 4;\n"
    "  if (r && (r.ok || r.status > 0)) { this.status = r.status; this.statusText = "
    "stTxt(r.status); this.responseText = this.response = r.body; this._rawHdrs = r.headers;\n"
    "    if (typeof this.onreadystatechange === 'function') this.onreadystatechange.call(this, new "
    "Event('readystatechange')); this.dispatchEvent(new Event('readystatechange'));\n"
    "    if (typeof this.onload === 'function') this.onload.call(this, new Event('load')); "
    "this.dispatchEvent(new Event('load'));\n"
    "  } else { this.status = 0; if (typeof this.onreadystatechange === 'function') "
    "this.onreadystatechange.call(this, new Event('readystatechange'));\n"
    "    if (typeof this.onerror === 'function') this.onerror.call(this, new Event('error')); "
    "this.dispatchEvent(new Event('error')); } };\n"
    "G.XMLHttpRequest = XMLHttpRequest;\n",

    /* Chunk 5: Modern Web APIs (TextEncoder/Decoder, DOMParser, FormData, Headers, AbortController,
       Observers, crypto, CSS, Element/Document extras) */
    "function TextEncoder() { this.encoding = 'utf-8'; }\n"
    "TextEncoder.prototype.encode = function(str) { str = String(str == null ? '' : str); var out "
    "= [];\n"
    "  for (var i = 0; i < str.length; i++) { var c = str.charCodeAt(i);\n"
    "    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < str.length) { var lo = str.charCodeAt(++i); c = "
    "0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); }\n"
    "    if (c < 0x80) out.push(c);\n"
    "    else if (c < 0x800) out.push(0xC0 | (c >> 6), 0x80 | (c & 63));\n"
    "    else if (c < 0x10000) out.push(0xE0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & "
    "63));\n"
    "    else out.push(0xF0 | (c >> 18), 0x80 | ((c >> 12) & 63), 0x80 | ((c >> 6) & 63), 0x80 | "
    "(c & 63)); }\n"
    "  return new Uint8Array(out); };\n"
    "function TextDecoder(enc) { this.encoding = String(enc || 'utf-8').toLowerCase(); }\n"
    "TextDecoder.prototype.decode = function(buf) { if (!buf) return '';\n"
    "  var b = buf instanceof Uint8Array ? buf : (ArrayBuffer.isView(buf) ? new "
    "Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength) : new Uint8Array(buf));\n"
    "  var out = '', i = 0, n = b.length;\n"
    "  while (i < n) { var c = b[i++];\n"
    "    if (c < 0x80) out += String.fromCharCode(c);\n"
    "    else if ((c & 0xE0) === 0xC0 && i < n) out += String.fromCharCode(((c & 31) << 6) | "
    "(b[i++] & 63));\n"
    "    else if ((c & 0xF0) === 0xE0 && i + 1 < n) out += String.fromCharCode(((c & 15) << 12) | "
    "((b[i++] & 63) << 6) | (b[i++] & 63));\n"
    "    else if ((c & 0xF8) === 0xF0 && i + 2 < n) { var cp = ((c & 7) << 18) | ((b[i++] & 63) << "
    "12) | ((b[i++] & 63) << 6) | (b[i++] & 63); cp -= 0x10000; out += String.fromCharCode(0xD800 "
    "| (cp >> 10), 0xDC00 | (cp & 1023)); }\n"
    "    else out += '\\uFFFD'; } return out; };\n"
    "G.TextEncoder = TextEncoder; G.TextDecoder = TextDecoder;\n"
    "function Headers(init) { this._m = new Map(); if (init instanceof Headers) "
    "init._m.forEach(function(v, k){ this._m.set(k, v); }, this);\n"
    "  else if (Array.isArray(init)) init.forEach(function(x){ this.append(x[0], x[1]); }, this);\n"
    "  else if (init && typeof init === 'object') Object.keys(init).forEach(function(k){ "
    "this.set(k, init[k]); }, this); }\n"
    "Headers.prototype = { constructor: Headers,\n"
    "  append: function(k, v){ k = String(k).toLowerCase(); var ex = this._m.get(k); "
    "this._m.set(k, ex ? ex + ', ' + String(v) : String(v)); },\n"
    "  set: function(k, v){ this._m.set(String(k).toLowerCase(), String(v)); },\n"
    "  get: function(k){ var v = this._m.get(String(k).toLowerCase()); return v === undefined ? "
    "null : v; },\n"
    "  has: function(k){ return this._m.has(String(k).toLowerCase()); }, delete: function(k){ "
    "this._m.delete(String(k).toLowerCase()); },\n"
    "  forEach: function(cb, ctx){ this._m.forEach(function(v, k){ cb.call(ctx, v, k, this); }, "
    "this); },\n"
    "  entries: function(){ return this._m.entries(); }, keys: function(){ return this._m.keys(); "
    "}, values: function(){ return this._m.values(); } };\n"
    "Headers.prototype[Symbol.iterator] = Headers.prototype.entries; G.Headers = Headers;\n"
    "function AbortSignal() { this.aborted = false; this.reason = undefined; this.onabort = null; "
    "} ET(AbortSignal.prototype);\n"
    "function AbortController() { this.signal = new AbortSignal(); }\n"
    "AbortController.prototype.abort = function(r){ if (this.signal.aborted) return; "
    "this.signal.aborted = true; this.signal.reason = r === undefined ? new Error('AbortError') : "
    "r; this.signal.dispatchEvent(new Event('abort')); };\n"
    "G.AbortController = AbortController; G.AbortSignal = AbortSignal;\n"
    "function FormData(form) { this._p = [];\n"
    "  if (form && form.querySelectorAll) "
    "form.querySelectorAll('input,textarea,select').forEach(function(el){\n"
    "    var nm = el.getAttribute('name'); if (!nm || el.disabled) return;\n"
    "    var tp = (el.getAttribute('type') || '').toLowerCase();\n"
    "    if ((tp === 'checkbox' || tp === 'radio') && !el.checked) return;\n"
    "    this._p.push([nm, el.value || '']); }, this); }\n"
    "FormData.prototype = { constructor: FormData,\n"
    "  append: function(k, v){ this._p.push([String(k), String(v)]); },\n"
    "  delete: function(k){ k = String(k); this._p = this._p.filter(function(x){ return x[0] !== "
    "k; }); },\n"
    "  get: function(k){ k = String(k); for (var i = 0; i < this._p.length; i++) if (this._p[i][0] "
    "=== k) return this._p[i][1]; return null; },\n"
    "  getAll: function(k){ k = String(k); return this._p.filter(function(x){ return x[0] === k; "
    "}).map(function(x){ return x[1]; }); },\n"
    "  has: function(k){ return this.get(k) !== null; },\n"
    "  set: function(k, v){ k = String(k); v = String(v); var f = false, o = []; "
    "this._p.forEach(function(x){ if (x[0] === k) { if (!f) { o.push([k, v]); f = true; } } else "
    "o.push(x); }); if (!f) o.push([k, v]); this._p = o; },\n"
    "  forEach: function(cb, ctx){ this._p.forEach(function(x){ cb.call(ctx, x[1], x[0], this); }, "
    "this); },\n"
    "  entries: function(){ return this._p.slice()[Symbol.iterator](); }, keys: function(){ return "
    "this._p.map(function(x){ return x[0]; })[Symbol.iterator](); }, values: function(){ return "
    "this._p.map(function(x){ return x[1]; })[Symbol.iterator](); } };\n"
    "FormData.prototype[Symbol.iterator] = FormData.prototype.entries; G.FormData = FormData;\n"
    "function DOMParser() {}\n"
    "DOMParser.prototype.parseFromString = function(str) { var root = wrap(N.createNode(1, "
    "'html')); root.innerHTML = String(str || '');\n"
    "  var d = Object.create(Node.prototype); d._nid = root._nid;\n"
    "  d.documentElement = root; d.body = root.querySelector('body') || root; d.head = "
    "root.querySelector('head') || root;\n"
    "  d.getElementById = function(id){ return root.querySelector('#' + String(id)); }; return d; "
    "};\n"
    "G.DOMParser = DOMParser;\n"
    "function NoopObs(cb){ this._cb = cb; } NoopObs.prototype = { observe: function(){}, "
    "unobserve: function(){}, disconnect: function(){}, takeRecords: function(){ return []; } };\n"
    "G.MutationObserver = G.IntersectionObserver = G.ResizeObserver = NoopObs;\n"
    "G.crypto = { getRandomValues: function(a){ for (var i = 0; i < a.length; i++) a[i] = "
    "(Math.random() * 256) | 0; return a; },\n"
    "  randomUUID: function(){ var h = '0123456789abcdef', s = ''; for (var i = 0; i < 36; i++) s "
    "+= (i===8||i===13||i===18||i===23) ? '-' : (i===14 ? '4' : h[(Math.random()*16)|0]); return "
    "s; } };\n"
    "G.structuredClone = function(v){ return v === undefined ? undefined : "
    "JSON.parse(JSON.stringify(v)); };\n"
    "G.CSS = { supports: function(p, v){ return !!(p && (v !== undefined || String(p).indexOf(':') "
    "> 0)); },\n"
    "  escape: function(s){ return String(s).replace(/([^a-zA-Z0-9_-])/g, '\\\\$1'); } };\n"
    "function toNode(a){ return (a && typeof a === 'object' && a._nid >= 0) ? a : "
    "wrap(N.createNode(3, String(a))); }\n"
    "Object.defineProperty(Node.prototype, 'isConnected', { get: function(){ for (var c = this; c; "
    "c = c.parentNode) if (c === _docObj) return true; return false; } });\n"
    "Object.defineProperty(Node.prototype, 'baseURI', { get: function(){ return _loc.href; } });\n"
    "Element.prototype.toggleAttribute = function(k, f){ k = String(k); var h = "
    "this.hasAttribute(k); if (f === true || (f === undefined && !h)) { if (!h) "
    "this.setAttribute(k, ''); return true; } if (h) this.removeAttribute(k); return false; };\n"
    "Element.prototype.getAttributeNames = function(){ var a = N.getAttrs(this._nid), o = []; for "
    "(var i = 0; i < a.length; i += 2) o.push(a[i]); return o; };\n"
    "Element.prototype.insertAdjacentText = function(pos, txt){ var t = wrap(N.createNode(3, "
    "String(txt))), p = this.parentNode, pl = String(pos).toLowerCase();\n"
    "  if (pl === 'beforebegin' && p) p.insertBefore(t, this); else if (pl === 'afterbegin') "
    "this.insertBefore(t, this.firstChild);\n"
    "  else if (pl === 'beforeend') this.appendChild(t); else if (pl === 'afterend' && p) "
    "p.insertBefore(t, this.nextSibling); };\n"
    "Element.prototype.insertAdjacentElement = function(pos, el){ if (!el || el._nid < 0) return "
    "null; var p = this.parentNode, pl = String(pos).toLowerCase();\n"
    "  if (pl === 'beforebegin' && p) p.insertBefore(el, this); else if (pl === 'afterbegin') "
    "this.insertBefore(el, this.firstChild);\n"
    "  else if (pl === 'beforeend') this.appendChild(el); else if (pl === 'afterend' && p) "
    "p.insertBefore(el, this.nextSibling); return el; };\n"
    "Element.prototype.before = function(){ var p = this.parentNode; if (!p) return; for (var i = "
    "0; i < arguments.length; i++) p.insertBefore(toNode(arguments[i]), this); };\n"
    "Element.prototype.after = function(){ var p = this.parentNode; if (!p) return; var nxt = "
    "this.nextSibling; for (var i = 0; i < arguments.length; i++) "
    "p.insertBefore(toNode(arguments[i]), nxt); };\n"
    "Element.prototype.replaceWith = function(){ var p = this.parentNode; if (!p) return; for (var "
    "i = 0; i < arguments.length; i++) p.insertBefore(toNode(arguments[i]), this); "
    "p.removeChild(this); };\n"
    "Element.prototype.replaceChildren = function(){ while (this.firstChild) "
    "this.removeChild(this.firstChild); this.append.apply(this, arguments); };\n"
    "Element.prototype.scrollIntoView = function(){};\n"
    "Object.defineProperties(_docObj, {\n"
    "  currentScript: { get: function(){ return wrap(N.docParts(4)); } },\n"
    "  forms: { get: function(){ return _docObj.getElementsByTagName('form'); } },\n"
    "  images: { get: function(){ return _docObj.getElementsByTagName('img'); } },\n"
    "  links: { get: function(){ return _docObj.querySelectorAll('a[href]'); } },\n"
    "  scripts: { get: function(){ return _docObj.getElementsByTagName('script'); } },\n"
    "  styleSheets: { get: function(){ return []; } },\n"
    "  activeElement: { get: function(){ return _docObj.body; } },\n"
    "  scrollingElement: { get: function(){ return _docObj.documentElement; } },\n"
    "  hidden: { get: function(){ return false; } }, visibilityState: { get: function(){ return "
    "'visible'; } }\n"
    "});\n"
    "_docObj.hasFocus = function(){ return true; };\n"
    "G.__bjsFinishLoad = function() { _docObj.readyState = 'interactive'; "
    "_docObj.dispatchEvent(new Event('DOMContentLoaded', { bubbles: true, cancelable: false }));\n"
    "  _docObj.readyState = 'complete'; var lev = new Event('load', { bubbles: false, cancelable: "
    "false }); G.dispatchEvent(lev);\n"
    "  var b = _docObj.body; if (b) { var ol = N.getAttr(b._nid, 'onload'); if (ol) { try { (new "
    "Function('event', ol)).call(G, lev); } catch(e) { N.reportError(String(e && e.stack ? e.stack "
    ": e)); } } } };\n"
    "G.__bjsDispatchClick = function(nid, oc) { var ev = new Event('click', { bubbles: true, "
    "cancelable: true }), el = nid > 0 ? wrap(nid) : null;\n"
    "  if (el) el.dispatchEvent(ev, oc || null); else if (oc) { try { (new Function('event', "
    "oc)).call(G, ev); } catch(e) { N.reportError(String(e && e.stack ? e.stack : e)); } } };\n"
    "})(globalThis, globalThis.__bjsNative); delete globalThis.__bjsNative;\n",
    NULL};

/* ============================================================================
 * Script Execution & Public C API
 * ============================================================================ */

static int bjs_script_type_is_js(const char *type_attr)
{
    char buf[64];
    const char *semi;
    size_t n;

    if (!type_attr || !type_attr[0]) {
        return 1;
    }

    while (*type_attr && isspace((unsigned char)*type_attr)) {
        type_attr++;
    }
    semi = strchr(type_attr, ';');
    n = semi ? (size_t)(semi - type_attr) : strlen(type_attr);
    while (n > 0 && isspace((unsigned char)type_attr[n - 1])) {
        n--;
    }

    if (n == 0) {
        return 1;
    }

    if (n >= sizeof(buf)) {
        return 0;
    }

    memcpy(buf, type_attr, n);
    buf[n] = '\0';
    return bnet_str_ieq(buf, "text/javascript") || bnet_str_ieq(buf, "application/javascript") ||
           bnet_str_ieq(buf, "application/x-javascript") || bnet_str_ieq(buf, "text/ecmascript") ||
           bnet_str_ieq(buf, "application/ecmascript") || bnet_str_ieq(buf, "text/jscript") ||
           bnet_str_ieq(buf, "module");
}

static void bjs_collect_scripts(JsNode *n, JsNode ***list, int *count, int *cap)
{
    JsNode *c;

    if (!n) {
        return;
    }

    if (n->type == JSN_ELEMENT && n->tag && strcmp(n->tag, "script") == 0) {
        if (*count >= *cap) {
            int ncap = *cap ? (*cap * 2) : 16;

            JsNode **nl = (JsNode **)realloc(*list, (size_t)ncap * sizeof(JsNode *));
            if (!nl) {
                return;
            }

            *list = nl;
            *cap = ncap;
        }

        (*list)[(*count)++] = n;
        return;
    }

    for (c = n->first_child; c; c = c->next_sibling) {
        bjs_collect_scripts(c, list, count, cap);
    }
}

static void bjs_eval_script_code(BrowserJs *js, const char *code, size_t code_len,
                                 const char *filename)
{
    JSValue val;
    double now = bjs_now_ms(js);
    double timeout = (double)(js->opts.timeout_ms > 0 ? js->opts.timeout_ms : 500);

    if (!code || code_len == 0) {
        return;
    }

    if (js->page_deadline_ms > 0.0 && now >= js->page_deadline_ms) {
        return;
    }

    js->script_deadline_ms = now + timeout;
    js->interrupted = 0;
    js->script_count++;

    val = JS_Eval(js->ctx, code, code_len, filename ? filename : "<script>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(val)) {
        bjs_log_exception(js);
        js->interrupted = 0;
    } else {
        JS_FreeValue(js->ctx, val);
    }

    bjs_drain_microtasks(js);
    js->script_deadline_ms = 0.0;
}

static int bjs_run_bootstrap(BrowserJs *js)
{
    size_t total = 0, pos = 0;
    int i;
    char *code;
    JSValue global = JS_GetGlobalObject(js->ctx), nat = JS_NewObject(js->ctx), val;
    JS_SetPropertyFunctionList(js->ctx, nat, k_native_funcs,
                               (int)(sizeof(k_native_funcs) / sizeof(k_native_funcs[0])));
    JS_SetPropertyStr(js->ctx, global, "__bjsNative", nat);
    JS_FreeValue(js->ctx, global);
    for (i = 0; k_bootstrap_chunks[i]; i++) {
        total += strlen(k_bootstrap_chunks[i]);
    }

    code = (char *)malloc(total + 1);
    if (!code) {
        return 0;
    }

    for (i = 0; k_bootstrap_chunks[i]; i++) {
        size_t n = strlen(k_bootstrap_chunks[i]);
        memcpy(code + pos, k_bootstrap_chunks[i], n);
        pos += n;
    }
    code[total] = '\0';
    val = JS_Eval(js->ctx, code, total, "<bootstrap>", JS_EVAL_TYPE_GLOBAL);
    free(code);

    if (JS_IsException(val)) {
        bjs_log_exception(js);
        return 0;
    }

    JS_FreeValue(js->ctx, val);
    return 1;
}

int bjs_available(void) { return 1; }

BrowserJs *bjs_create_and_run(const char *page_url, const char *html, size_t html_len,
                              const BjsLoadOpts *opts)
{
    BrowserJs *js;
    JsNode **scripts = NULL;
    int scount = 0, scap = 0, i, ext_fetched = 0;

    js = (BrowserJs *)calloc(1, sizeof(BrowserJs));
    if (!js) {
        return NULL;
    }

    QueryPerformanceFrequency(&js->qpc_freq);
    js->start_ms = bjs_now_ms(js);
    snprintf(js->page_url, sizeof(js->page_url), "%s",
             (page_url && page_url[0]) ? page_url : "about:blank");
    bjs_compute_origin(js->page_url, js->origin, sizeof(js->origin));

    if (opts) {
        js->opts = *opts;

        if (opts->ca_path && opts->ca_path[0]) {
            snprintf(js->ca_path_buf, sizeof(js->ca_path_buf), "%s", opts->ca_path);
        }

        if (opts->insecure_origin && opts->insecure_origin[0]) {
            snprintf(js->insecure_origin_buf, sizeof(js->insecure_origin_buf), "%s",
                     opts->insecure_origin);
        }
    }

    if (js->opts.timeout_ms <= 0) {
        js->opts.timeout_ms = 500;
    }

    if (js->opts.page_budget_ms <= 0) {
        js->opts.page_budget_ms = 2000;
    }

    js->doc = bjs_node_create(js, JSN_DOCUMENT, NULL);
    if (!js->doc) {
        bjs_destroy(js);
        return NULL;
    }

    if (html && html_len > 0) {
        bjs_parse_html_into(js, js->doc, html, html_len, 1);
    }

    bjs_ensure_doc_structure(js);

    js->rt = JS_NewRuntime();
    if (!js->rt) {
        bjs_destroy(js);
        return NULL;
    }

    JS_SetMemoryLimit(js->rt, BJS_MEM_LIMIT);
    JS_SetMaxStackSize(js->rt, BJS_STACK_LIMIT);
    JS_SetInterruptHandler(js->rt, bjs_interrupt_handler, js);

    js->ctx = JS_NewContext(js->rt);
    if (!js->ctx) {
        bjs_destroy(js);
        return NULL;
    }

    JS_SetContextOpaque(js->ctx, js);

    if (!bjs_run_bootstrap(js)) {
        bjs_destroy(js);
        return NULL;
    }

    bjs_collect_scripts(js->doc, &scripts, &scount, &scap);
    js->page_deadline_ms = bjs_now_ms(js) + (double)js->opts.page_budget_ms;

    for (i = 0; i < scount; i++) {
        JsNode *sn = scripts[i];
        const char *type_attr = bjs_node_get_attr(sn, "type");
        const char *src_attr = bjs_node_get_attr(sn, "src");

        if (bjs_now_ms(js) >= js->page_deadline_ms) {
            break;
        }

        if (!bjs_script_type_is_js(type_attr)) {
            continue;
        }

        js->current_script = sn;
        js->write_after = sn;

        if (src_attr && src_attr[0]) {
            if (js->opts.fetch_external && ext_fetched < BJS_MAX_EXT_SCRIPTS) {
                char resolved[BNET_MAX_URL];
                FetchOpts fopts;
                BjsFetchCancel cancel;
                FetchResult *fr;
                double t0;
                ext_fetched++;
                bnet_resolve_rel_url(js->page_url, src_attr, resolved, sizeof(resolved));
                memset(&fopts, 0, sizeof(fopts));
                fopts.method = "GET";
                fopts.ca_path = js->ca_path_buf[0] ? js->ca_path_buf : NULL;
                fopts.tls_flags = js->opts.tls_flags;
                fopts.insecure_origin = js->insecure_origin_buf[0] ? js->insecure_origin_buf : NULL;
                fopts.max_body = BJS_MAX_SCRIPT_SIZE;
                fopts.no_meta_refresh = 1;
                cancel.deadline_ms = bnet_now_ms() + BJS_EXT_TIMEOUT_MS;
                fopts.is_canceled = bjs_fetch_is_canceled;
                fopts.cancel_ctx = &cancel;
                t0 = bjs_now_ms(js);
                fr = bnet_fetch(resolved, &fopts);
                {
                    double el = bjs_now_ms(js) - t0;
                    if (el > 0.0) {
                        js->page_deadline_ms += el;
                    }
                }

                if (fr) {
                    if (fr->ok && fr->body && fr->body_len > 0) {
                        bjs_eval_script_code(js, fr->body, fr->body_len, resolved);
                    }

                    bnet_free_result(fr);
                }
            }
        } else {
            char *code = NULL;
            size_t clen = 0, ccap = 0;
            bjs_collect_text(sn, &code, &clen, &ccap);

            if (code && clen > 0) {
                char fname[32];
                snprintf(fname, sizeof(fname), "<script:%d>", i + 1);
                bjs_eval_script_code(js, code, clen, fname);
            }

            free(code);
        }

        js->current_script = js->write_after = NULL;
    }
    free(scripts);

    if (bjs_now_ms(js) < js->page_deadline_ms) {
        JSValue global = JS_GetGlobalObject(js->ctx);
        JSValue fn = JS_GetPropertyStr(js->ctx, global, "__bjsFinishLoad");
        JS_FreeValue(js->ctx, global);

        if (JS_IsFunction(js->ctx, fn)) {
            js->script_deadline_ms = bjs_now_ms(js) + (double)js->opts.timeout_ms;

            JSValue res = JS_Call(js->ctx, fn, JS_UNDEFINED, 0, NULL);
            if (JS_IsException(res)) {
                bjs_log_exception(js);
                js->interrupted = 0;
            } else {
                JS_FreeValue(js->ctx, res);
            }

            js->script_deadline_ms = 0.0;
        }

        JS_FreeValue(js->ctx, fn);
        bjs_drain_timers(js, 1, 64);
    }

    js->page_deadline_ms = js->script_deadline_ms = 0.0;
    return js;
}

void bjs_destroy(BrowserJs *js)
{
    int i;

    if (!js) {
        return;
    }

    if (js->rt) {
        JS_UpdateStackTop(js->rt);
    }

    if (js->ctx) {
        JS_FreeContext(js->ctx);
    }

    if (js->rt) {
        JS_FreeRuntime(js->rt);
    }

    for (i = 0; i < js->next_nid; i++) {
        if (js->nodes && js->nodes[i]) {
            bjs_node_free_fields(js->nodes[i]);
        }
    }
    free(js->nodes);
    free(js->console_buf);
    free(js);
}

int bjs_is_dirty(const BrowserJs *js) { return js ? js->dirty : 0; }

char *bjs_serialize_html(BrowserJs *js, size_t *out_len)
{
    char *buf = NULL;
    size_t len = 0, cap = 0;

    if (out_len) {
        *out_len = 0;
    }

    if (!js || !js->doc) {
        return NULL;
    }

    if (js->has_doctype) {
        bnet_append_buf(&buf, &len, &cap, "<!DOCTYPE html>\n", 16, BJS_MAX_HTML_OUT);
    }

    bjs_serialize_node(js->doc, &buf, &len, &cap, 1);

    if (!buf) {
        buf = bjs_strdup("");
        len = 0;
    } else {
        buf[len] = '\0';
    }

    js->dirty = 0;

    if (out_len) {
        *out_len = len;
    }

    return buf;
}

int bjs_dispatch_click(BrowserJs *js, const char *elem_id, const char *bjs_id,
                       const char *onclick_attr)
{
    JsNode *target = NULL;
    int nid = -1;
    JSValue global, fn, args[2], res;

    if (!js || !js->ctx) {
        return 0;
    }

    JS_UpdateStackTop(js->rt);

    if (bjs_id && bjs_id[0]) {
        nid = atoi(bjs_id);
        target = bjs_get_node(js, nid);
    }

    if (!target && elem_id && elem_id[0]) {
        target = bjs_find_by_id(js->doc, elem_id);
        if (target) {
            nid = target->nid;
        }
    }

    if (!target && (!onclick_attr || !onclick_attr[0])) {
        return 0;
    }

    global = JS_GetGlobalObject(js->ctx);
    fn = JS_GetPropertyStr(js->ctx, global, "__bjsDispatchClick");
    JS_FreeValue(js->ctx, global);

    if (!JS_IsFunction(js->ctx, fn)) {
        JS_FreeValue(js->ctx, fn);
        return 0;
    }

    js->script_deadline_ms = bjs_now_ms(js) + (double)js->opts.timeout_ms;
    js->interrupted = 0;
    args[0] = JS_NewInt32(js->ctx, target ? target->nid : -1);
    args[1] = (onclick_attr && onclick_attr[0]) ? JS_NewString(js->ctx, onclick_attr) : JS_NULL;
    res = JS_Call(js->ctx, fn, JS_UNDEFINED, 2, args);
    JS_FreeValue(js->ctx, args[0]);
    JS_FreeValue(js->ctx, args[1]);
    JS_FreeValue(js->ctx, fn);

    if (JS_IsException(res)) {
        bjs_log_exception(js);
        js->interrupted = 0;
    } else {
        JS_FreeValue(js->ctx, res);
    }

    bjs_drain_timers(js, 1, 64);
    js->script_deadline_ms = 0.0;
    return (js->dirty || js->has_nav) ? 1 : 0;
}

int bjs_tick_timers(BrowserJs *js)
{
    if (!js || !js->ctx) {
        return 0;
    }

    JS_UpdateStackTop(js->rt);
    js->script_deadline_ms = bjs_now_ms(js) + (double)js->opts.timeout_ms;
    js->interrupted = 0;
    bjs_drain_timers(js, 0, 32);
    js->script_deadline_ms = 0.0;
    return (js->dirty || js->has_nav) ? 1 : 0;
}

int bjs_take_navigation(BrowserJs *js, char *out_url, size_t cap)
{
    if (!js || !js->has_nav) {
        if (out_url && cap > 0) {
            out_url[0] = '\0';
        }

        return 0;
    }

    if (out_url && cap > 0) {
        snprintf(out_url, cap, "%s", js->nav_url);
    }

    js->has_nav = 0;
    js->nav_url[0] = '\0';
    return 1;
}

const char *bjs_title(const BrowserJs *js) { return (js && js->title[0]) ? js->title : ""; }
const char *bjs_console_log(const BrowserJs *js)
{
    return (js && js->console_buf) ? js->console_buf : "";
}
int bjs_script_count(const BrowserJs *js) { return js ? js->script_count : 0; }
int bjs_error_count(const BrowserJs *js) { return js ? js->error_count : 0; }

#endif /* PETRA_HAVE_QUICKJS */

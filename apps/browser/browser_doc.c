/* browser_doc.c - HTML/CSS parser, table & word-wrap layout engine, image
 * decoding, multi-field forms, anchors, and --dump text support.
 */
#define _CRT_SECURE_NO_WARNINGS
#define MINI_HAVE_CRT
#include "browser_doc.h"
#include "browser_img.h"
#include "ui.h"
#include "imgdec.h"
#include "imgpng.h"
#include "imgjpeg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ built-in home page */

static const char k_home_html[] =
    "<html><head><title>Petra Browser - Start</title></head><body>"
    "<h1>Petra Browser</h1>"
    "<p>Minimalist native HTTP/1.1 + HTTPS (TLS 1.3/1.2) browser on PetraOS (Win32 GDI + Winsock "
    "2).</p>"
    "<hr>"
    "<h2>Web &amp; HTTPS Test Sites</h2>"
    "<ul>"
    "<li><a href=\"https://example.com/\">https://example.com/</a> - IANA example domain "
    "(HTTPS)</li>"
    "<li><a href=\"https://lite.duckduckgo.com/lite/\">https://lite.duckduckgo.com/lite/</a> - "
    "Lightweight HTTPS web search</li>"
    "<li><a href=\"https://news.ycombinator.com/\">https://news.ycombinator.com/</a> - Hacker News "
    "(HTTPS + tables)</li>"
    "<li><a "
    "href=\"https://en.wikipedia.org/wiki/Operating_system\">https://en.wikipedia.org/wiki/"
    "Operating_system</a> - Wikipedia article (HTTPS + gzip)</li>"
    "<li><a href=\"http://neverssl.com/\">http://neverssl.com/</a> - Plain-HTTP connectivity "
    "test</li>"
    "<li><a href=\"http://info.cern.ch/\">http://info.cern.ch/</a> - The world's first website "
    "(clean HTML)</li>"
    "<li><a href=\"http://68k.news/\">http://68k.news/</a> - Lightweight news headlines</li>"
    "<li><a href=\"http://frogfind.com/\">http://frogfind.com/</a> - Plain-HTTP web search</li>"
    "</ul>"
    "<h2>Search the Web (FrogFind)</h2>"
    "<form action=\"http://frogfind.com/\" method=\"get\">"
    "<input type=\"text\" name=\"q\" placeholder=\"Search the web...\" value=\"\">"
    "<input type=\"submit\" value=\"Search\">"
    "</form>"
    "<hr>"
    "<h2>Local / QEMU Endpoints</h2>"
    "<ul>"
    "<li><a href=\"http://10.0.2.2:8080/\">http://10.0.2.2:8080/</a> - Host HTTP server from QEMU "
    "user-net</li>"
    "<li><a href=\"http://127.0.0.1/\">http://127.0.0.1/</a> - Local loopback test</li>"
    "</ul>"
    "<blockquote>Shortcuts: Ctrl+L address bar, Ctrl+T/W/Tab tabs, Ctrl+F find in page, "
    "F5 reload, Ctrl+U source, Ctrl+D theme, Ctrl++/Ctrl+-/Ctrl+0 zoom, Alt+Left or Backspace "
    "back.</blockquote>"
    "</body></html>";

const char *bdoc_home_html(size_t *len_out)
{
    if (len_out) {
        *len_out = sizeof k_home_html - 1;
    }

    return k_home_html;
}

/* ------------------------------------------------------------------ font width cache */

typedef struct FontWidths {
    HFONT font;
    int ok;
    INT w[256];
} FontWidths;

static FontWidths g_widths[10];

void bdoc_widths_reset(void) { memset(g_widths, 0, sizeof g_widths); }

HFONT bdoc_font_for_style(const DocFonts *f, int style)
{
    switch (style) {
    case ST_H1: return f->h1;
    case ST_H2: return f->h2;
    case ST_H3:
    case ST_BOLD:
    case ST_SUBMIT: return f->bold;
    case ST_CODE:
    case ST_PRE: return f->mono;
    case ST_SMALL: return f->small_f ? f->small_f : f->body;
    default: return f->body;
    }
}

int bdoc_line_h_for_style(const DocFonts *f, int style)
{
    switch (style) {
    case ST_H1: return f->h1_h + 6;
    case ST_H2: return f->h2_h + 5;
    case ST_H3: return f->body_h + 5;
    case ST_PRE: return f->mono_h + 3;
    case ST_SMALL: return (f->small_h ? f->small_h : f->body_h) + 4;
    default: return f->body_h + 5;
    }
}

int bdoc_measure_text(HDC dc, HFONT font, const char *s, int len)
{
    SIZE sz = {0, 0};
    FontWidths *fw = NULL;
    int i, sum = 0;

    if (len <= 0) {
        return 0;
    }

    for (i = 0; i < (int)(sizeof g_widths / sizeof g_widths[0]); i++) {
        if (g_widths[i].font == font) {
            fw = &g_widths[i];
            break;
        }

        if (!g_widths[i].font && dc) {
            HGDIOBJ old = SelectObject(dc, font);
            fw = &g_widths[i];
            fw->font = font;
            fw->ok = GetCharWidth32A(dc, 0, 255, fw->w) != 0;
            SelectObject(dc, old);
            break;
        }
    }

    if (fw && fw->ok) {
        for (i = 0; i < len; i++) {
            sum += fw->w[(unsigned char)s[i]];
        }
        return sum > 0 ? sum : len * 8;
    }

    if (dc) {
        HGDIOBJ old = SelectObject(dc, font);
        GetTextExtentPoint32A(dc, s, len, &sz);
        SelectObject(dc, old);
    }

    return sz.cx > 0 ? sz.cx : len * 8;
}

/* ------------------------------------------------------------------ image decoder */

static SRWLOCK g_img_lock = SRWLOCK_INIT;

int bdoc_decode_image_bytes(const unsigned char *data, size_t len, DocImage *out)
{
    if (bimg_is_webp_bytes(data, len) || bimg_is_svg_bytes(data, len)) {
        if (bimg_decode_extra(data, len, out->attr_w, out->attr_h, &out->w, &out->h, &out->alpha,
                              &out->px)) {
            out->state = IMG_READY;
            return 1;
        }

        return 0;
    }

    Image im;
    memset(&im, 0, sizeof im);
    AcquireSRWLockExclusive(&g_img_lock);
    const char *err = img_decode(data, len, &im);
    ReleaseSRWLockExclusive(&g_img_lock);

    if (err || !im.px || im.w <= 0 || im.h <= 0) {
        img_free(&im);
        return 0;
    }

    /* Reject huge images in browser (> 16M pixels = 64 MB) */
    if ((size_t)im.w * (size_t)im.h > 16u * 1024u * 1024u) {
        img_free(&im);
        return 0;
    }

    out->w = im.w;
    out->h = im.h;
    out->alpha = im.alpha;
    out->px = im.px;
    out->state = IMG_READY;
    return 1;
}

void bdoc_free_pixels(unsigned int *px)
{
    if (px) {
        VirtualFree(px, 0, MEM_RELEASE);
    }
}

void bdoc_free_image_pixels(DocImage *im)
{
    if (im) {
        bdoc_free_pixels(im->px);
        im->px = NULL;
    }
}

/* ------------------------------------------------------------------ doc storage */

static size_t arena_append(DocState *doc, const char *s, int len)
{
    if (len <= 0) {
        return doc->arena_len;
    }

    if (doc->arena_len + (size_t)len + 1 > doc->arena_cap) {
        size_t nc = doc->arena_cap ? doc->arena_cap * 2 : 16384;
        while (nc < doc->arena_len + (size_t)len + 1) {
            nc *= 2;
        }

        char *na = (char *)realloc(doc->arena, nc);
        if (!na) {
            return doc->arena_len;
        }

        doc->arena = na;
        doc->arena_cap = nc;
    }

    size_t off = doc->arena_len;
    memcpy(doc->arena + off, s, (size_t)len);
    doc->arena_len += (size_t)len;
    doc->arena[doc->arena_len] = 0;
    return off;
}

const char *bdoc_run_text(const DocState *doc, const Run *r)
{
    return (r && r->len > 0 && doc->arena && r->text_off < doc->arena_len)
               ? doc->arena + r->text_off
               : "";
}

void bdoc_free_images(DocState *doc)
{
    for (int i = 0; i < doc->nimgs; i++) {
        bdoc_free_image_pixels(&doc->imgs[i]);
    }
    free(doc->imgs);
    doc->imgs = NULL;
    doc->nimgs = doc->imgs_cap = 0;
}

void bdoc_clear(DocState *doc, int keep_images)
{
    doc->nruns = 0;
    doc->arena_len = 0;
    doc->nlinks = 0;
    doc->nforms = 0;
    doc->nctrls = 0;
    doc->nanchors = 0;
    doc->doc_h = BDOC_PAGE_PAD_Y;
    doc->has_page_bg = 0;

    if (!keep_images) {
        bdoc_free_images(doc);
    }
}

static int add_link(DocState *doc, const char *url)
{
    if (!url || !url[0]) {
        return -1;
    }

    if (doc->nlinks >= doc->links_cap) {
        int nc = doc->links_cap ? doc->links_cap * 2 : 64;

        LinkItem *nl = (LinkItem *)realloc(doc->links, (size_t)nc * sizeof *nl);
        if (!nl) {
            return -1;
        }

        doc->links = nl;
        doc->links_cap = nc;
    }

    scpy(doc->links[doc->nlinks].url, url, sizeof doc->links[0].url);
    return doc->nlinks++;
}

static int add_form(DocState *doc, const char *action, int is_post)
{
    if (doc->nforms >= doc->forms_cap) {
        int nc = doc->forms_cap ? doc->forms_cap * 2 : 8;

        FormGroup *nf = (FormGroup *)realloc(doc->forms, (size_t)nc * sizeof *nf);
        if (!nf) {
            return -1;
        }

        doc->forms = nf;
        doc->forms_cap = nc;
    }

    FormGroup *fg = &doc->forms[doc->nforms];
    memset(fg, 0, sizeof *fg);
    scpy(fg->action, action ? action : "", sizeof fg->action);
    fg->is_post = is_post;
    return doc->nforms++;
}

static int add_ctrl(DocState *doc, int form_idx, int kind, const char *name, const char *val,
                    const char *ph, int checked)
{
    if (doc->nctrls >= doc->ctrls_cap) {
        int nc = doc->ctrls_cap ? doc->ctrls_cap * 2 : 16;

        FormCtrl *ncp = (FormCtrl *)realloc(doc->ctrls, (size_t)nc * sizeof *ncp);
        if (!ncp) {
            return -1;
        }

        doc->ctrls = ncp;
        doc->ctrls_cap = nc;
    }

    FormCtrl *c = &doc->ctrls[doc->nctrls];
    memset(c, 0, sizeof *c);
    c->form_idx = form_idx;
    c->kind = kind;
    scpy(c->name, name ? name : "", sizeof c->name);
    scpy(c->value, val ? val : "", sizeof c->value);
    scpy(c->placeholder, ph ? ph : "", sizeof c->placeholder);
    c->val_len = (int)strlen(c->value);
    c->val_cur = c->val_len;
    c->checked = checked;
    return doc->nctrls++;
}

static int find_or_add_img(DocState *doc, const char *url, const char *alt, int aw, int ah)
{
    for (int i = 0; i < doc->nimgs; i++) {
        if (strcmp(doc->imgs[i].url, url) == 0) {
            if (!doc->imgs[i].alt[0] && alt && alt[0]) {
                scpy(doc->imgs[i].alt, alt, sizeof doc->imgs[0].alt);
            }

            if (aw > 0 && doc->imgs[i].attr_w <= 0) {
                doc->imgs[i].attr_w = aw;
            }

            if (ah > 0 && doc->imgs[i].attr_h <= 0) {
                doc->imgs[i].attr_h = ah;
            }

            return i;
        }
    }

    if (doc->nimgs >= 48) {
        return -1; /* cap per-page images */
    }

    if (doc->nimgs >= doc->imgs_cap) {
        int nc = doc->imgs_cap ? doc->imgs_cap * 2 : 16;

        DocImage *ni = (DocImage *)realloc(doc->imgs, (size_t)nc * sizeof *ni);
        if (!ni) {
            return -1;
        }

        doc->imgs = ni;
        doc->imgs_cap = nc;
    }

    DocImage *im = &doc->imgs[doc->nimgs];
    memset(im, 0, sizeof *im);
    scpy(im->url, url, sizeof im->url);
    scpy(im->alt, alt ? alt : "", sizeof im->alt);
    im->attr_w = aw;
    im->attr_h = ah;
    im->state = IMG_PENDING;
    return doc->nimgs++;
}

static void add_anchor(DocState *doc, const char *id, int y)
{
    if (!id || !id[0]) {
        return;
    }

    for (int i = 0; i < doc->nanchors; i++) {
        if (bnet_str_ieq(doc->anchors[i].id, id)) {
            return;
        }
    }

    if (doc->nanchors >= doc->anchors_cap) {
        int nc = doc->anchors_cap ? doc->anchors_cap * 2 : 32;

        DocAnchor *na = (DocAnchor *)realloc(doc->anchors, (size_t)nc * sizeof *na);
        if (!na) {
            return;
        }

        doc->anchors = na;
        doc->anchors_cap = nc;
    }

    scpy(doc->anchors[doc->nanchors].id, id, sizeof doc->anchors[0].id);
    doc->anchors[doc->nanchors].y = y;
    doc->nanchors++;
}

int bdoc_find_anchor(const DocState *doc, const char *frag)
{
    if (!frag || !frag[0]) {
        return -1;
    }

    for (int i = 0; i < doc->nanchors; i++) {
        if (bnet_str_ieq(doc->anchors[i].id, frag)) {
            return doc->anchors[i].y;
        }
    }
    return -1;
}

static Run *add_run_ex(DocState *doc, int x, int y, int w, int h, int style, unsigned flags,
                       COLORREF fg, COLORREF bg, int link_idx, int form_idx, int ctrl_idx,
                       int img_idx, const char *text, int len)
{
    if (doc->nruns >= doc->runs_cap) {
        int nc = doc->runs_cap ? doc->runs_cap * 2 : 256;

        Run *nr = (Run *)realloc(doc->runs, (size_t)nc * sizeof *nr);
        if (!nr) {
            return NULL;
        }

        doc->runs = nr;
        doc->runs_cap = nc;
    }

    Run *r = &doc->runs[doc->nruns++];
    r->x = x;
    r->y = y;
    r->w = w;
    r->h = h;
    r->style = style;
    r->flags = flags;
    r->fg = fg;
    r->bg = bg;
    r->link_idx = link_idx;
    r->form_idx = form_idx;
    r->ctrl_idx = ctrl_idx;
    r->img_idx = img_idx;
    r->text_off = (text && len > 0) ? arena_append(doc, text, len) : 0;
    r->len = (text && len > 0) ? len : 0;

    if (y + h > doc->doc_h) {
        doc->doc_h = y + h;
    }

    return r;
}

int bdoc_first_run_at_y(const DocState *doc, int min_y)
{
    /* Table / box runs may have y slightly out of order in rare cases; linear back-scan safety
     * margin */
    int lo = 0, hi = doc->nruns;
    while (lo < hi) {
        int mid = lo + ((hi - lo) >> 1);
        if (doc->runs[mid].y < min_y) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* ------------------------------------------------------------------ contrast & color helpers */

static int color_luma(COLORREF c)
{
    return (299 * GetRValue(c) + 587 * GetGValue(c) + 114 * GetBValue(c)) / 1000;
}

COLORREF bdoc_adapt_fg(COLORREF fg, COLORREF bg)
{
    int lf = color_luma(fg), lb = color_luma(bg);

    int diff = lf > lb ? lf - lb : lb - lf;
    if (diff >= 72) {
        return fg;
    }

    /* Invert brightness while preserving hue-ish saturation */
    int r = GetRValue(fg), g = GetGValue(fg), b = GetBValue(fg);

    if (lb < 128) {
        /* Dark background: lift dark text */
        r = 255 - (255 - r) / 2;
        g = 255 - (255 - g) / 2;

        b = 255 - (255 - b) / 2;
        if (color_luma(RGB(r, g, b)) < 175) {
            return C_TEXT;
        }
    } else {
        /* Light background: darken pale text */
        r /= 3;
        g /= 3;
        b /= 3;

        if (color_luma(RGB(r, g, b)) > 110) {
            return RGB(30, 32, 48);
        }
    }

    return RGB(r, g, b);
}

COLORREF bdoc_adapt_bg(COLORREF css_bg, COLORREF page_bg, int light_mode)
{
    if (light_mode) {
        return css_bg;
    }

    /* On dark canvas, soften stark white/very bright boxes into a subtle dark tint */
    int l = color_luma(css_bg);
    if (l > 210) {
        return RGB(38, 40, 56);
    }

    if (l > 160) {
        return RGB((GetRValue(css_bg) + 30) / 3, (GetGValue(css_bg) + 30) / 3,
                   (GetBValue(css_bg) + 45) / 3);
    }

    (void)page_bg;
    return css_bg;
}

static int hex_nibble(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }

    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }

    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }

    return -1;
}

static int parse_css_color(const char *v, COLORREF *out)
{
    while (*v == ' ' || *v == '\t') {
        v++;
    }

    if (!*v || bnet_str_iprefix(v, "transparent") || bnet_str_iprefix(v, "inherit") ||
        bnet_str_iprefix(v, "none")) {
        return 0;
    }

    if (v[0] == '#') {
        int d[6], n = 0;
        for (int i = 1; i <= 6 && v[i]; i++) {
            int h = hex_nibble((unsigned char)v[i]);
            if (h < 0) {
                break;
            }

            d[n++] = h;
        }

        if (n == 3) {
            *out = RGB(d[0] * 17, d[1] * 17, d[2] * 17);
            return 1;
        }

        if (n == 6) {
            *out = RGB((d[0] << 4) | d[1], (d[2] << 4) | d[3], (d[4] << 4) | d[5]);
            return 1;
        }

        return 0;
    }

    if (bnet_str_iprefix(v, "rgb(") || bnet_str_iprefix(v, "rgba(")) {
        const char *p = strchr(v, '(');
        if (!p) {
            return 0;
        }

        int r = 0, g = 0, b = 0;
        double a = 1.0;

        int got = sscanf(p + 1, " %d , %d , %d , %lf", &r, &g, &b, &a);
        if (got < 3) {
            got = sscanf(p + 1, " %d %d %d", &r, &g, &b);
        }

        if (got >= 3) {
            if (got >= 4 && a < 0.08) {
                return 0;
            }

            if (r < 0) {
                r = 0;
            }

            if (r > 255) {
                r = 255;
            }

            if (g < 0) {
                g = 0;
            }

            if (g > 255) {
                g = 255;
            }

            if (b < 0) {
                b = 0;
            }

            if (b > 255) {
                b = 255;
            }

            *out = RGB(r, g, b);
            return 1;
        }

        return 0;
    }

    static const struct {
        const char *name;
        COLORREF c;
    } k_colors[] = {{"black", RGB(0, 0, 0)},
                    {"white", RGB(255, 255, 255)},
                    {"red", RGB(220, 50, 47)},
                    {"green", RGB(42, 161, 152)},
                    {"blue", RGB(38, 139, 210)},
                    {"yellow", RGB(249, 226, 175)},
                    {"orange", RGB(250, 179, 135)},
                    {"purple", RGB(203, 166, 247)},
                    {"pink", RGB(245, 194, 231)},
                    {"cyan", RGB(137, 220, 235)},
                    {"magenta", RGB(211, 54, 130)},
                    {"gray", RGB(128, 128, 128)},
                    {"grey", RGB(128, 128, 128)},
                    {"lightgray", RGB(211, 211, 211)},
                    {"lightgrey", RGB(211, 211, 211)},
                    {"darkgray", RGB(100, 100, 100)},
                    {"darkgrey", RGB(100, 100, 100)},
                    {"silver", RGB(192, 192, 192)},
                    {"navy", RGB(0, 31, 128)},
                    {"teal", RGB(0, 128, 128)},
                    {"maroon", RGB(128, 0, 0)},
                    {"olive", RGB(128, 128, 0)},
                    {"lime", RGB(166, 227, 161)},
                    {"aqua", RGB(137, 220, 235)},
                    {"gold", RGB(249, 226, 175)},
                    {"crimson", RGB(220, 20, 60)},
                    {"indigo", RGB(75, 0, 130)},
                    {"brown", RGB(165, 42, 42)},
                    {"coral", RGB(255, 127, 80)},
                    {"salmon", RGB(250, 128, 114)},
                    {"steelblue", RGB(70, 130, 180)},
                    {"royalblue", RGB(65, 105, 225)},
                    {"whitesmoke", RGB(245, 245, 245)},
                    {"aliceblue", RGB(240, 248, 255)},
                    {"beige", RGB(245, 245, 220)},
                    {"ivory", RGB(255, 255, 240)}};
    char tok[32];
    int tl = 0;
    while (v[tl] && tl < 31 && v[tl] != ' ' && v[tl] != ';' && v[tl] != '!') {
        tok[tl] = v[tl], tl++;
    }
    tok[tl] = 0;
    for (int i = 0; i < (int)(sizeof k_colors / sizeof k_colors[0]); i++) {
        if (bnet_str_ieq(tok, k_colors[i].name)) {
            *out = k_colors[i].c;
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ lightweight CSS engine */

#define MAX_CSS_RULES 256

typedef struct CssProps {
    int display_none;
    int has_fg;
    COLORREF fg;
    int has_bg;
    COLORREF bg;
    int align;     /* 0=unset, 1=left, 2=center, 3=right */
    int bold;      /* -1=normal, 0=unset, 1=bold */
    int italic;    /* -1=normal, 0=unset, 1=italic */
    int underline; /* -1=none, 0=unset, 1=underline */
    int strike;    /* 0=unset, 1=line-through */
} CssProps;

typedef struct CssRule {
    char tag[24]; /* empty = any */
    char cls[48]; /* empty = any */
    char id[48];  /* empty = any */
    CssProps p;
} CssRule;

typedef struct CssSheet {
    CssRule rules[MAX_CSS_RULES];
    int nrules;
} CssSheet;

static void css_parse_decls(const char *s, const char *end, CssProps *p)
{
    while (s < end) {
        while (s < end && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == ';')) {
            s++;
        }

        if (s >= end) {
            break;
        }

        const char *ns = s;
        while (s < end && *s != ':' && *s != ';') {
            s++;
        }

        if (s >= end || *s == ';') {
            if (s < end) {
                s++;
            }

            continue;
        }

        const char *ne = s;
        while (ne > ns && (ne[-1] == ' ' || ne[-1] == '\t')) {
            ne--;
        }
        s++; /* skip ':' */
        while (s < end && (*s == ' ' || *s == '\t')) {
            s++;
        }
        const char *vs = s;
        while (s < end && *s != ';') {
            s++;
        }
        const char *ve = s;
        while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r' || ve[-1] == '\n')) {
            ve--;
        }

        char name[40], val[128];

        size_t nl = (size_t)(ne - ns), vl = (size_t)(ve - vs);
        if (nl == 0 || nl >= sizeof name || vl == 0) {
            continue;
        }

        if (vl >= sizeof val) {
            vl = sizeof val - 1;
        }

        memcpy(name, ns, nl);
        name[nl] = 0;
        memcpy(val, vs, vl);
        val[vl] = 0;

        /* Strip trailing !important */
        char *imp = strstr(val, "!");
        if (imp) {
            *imp = 0;
            while (imp > val && (imp[-1] == ' ' || imp[-1] == '\t')) {
                *--imp = 0;
            }
        }

        if (bnet_str_ieq(name, "display")) {
            if (bnet_str_ieq(val, "none")) {
                p->display_none = 1;
            } else {
                p->display_none = -1;
            }
        } else if (bnet_str_ieq(name, "visibility")) {
            if (bnet_str_ieq(val, "hidden")) {
                p->display_none = 1;
            }
        } else if (bnet_str_ieq(name, "color")) {
            COLORREF c;

            if (parse_css_color(val, &c)) {
                p->has_fg = 1;
                p->fg = c;
            }
        } else if (bnet_str_ieq(name, "background-color") || bnet_str_ieq(name, "background")) {
            COLORREF c;

            if (parse_css_color(val, &c)) {
                p->has_bg = 1;
                p->bg = c;
            }
        } else if (bnet_str_ieq(name, "text-align")) {
            if (bnet_str_ieq(val, "center")) {
                p->align = 2;
            } else if (bnet_str_ieq(val, "right")) {
                p->align = 3;
            } else if (bnet_str_ieq(val, "left")) {
                p->align = 1;
            }
        } else if (bnet_str_ieq(name, "font-weight")) {
            if (bnet_str_ieq(val, "bold") || bnet_str_ieq(val, "bolder") ||
                atoi(val) >= FW_SEMIBOLD) {
                p->bold = 1;
            } else if (bnet_str_ieq(val, "normal") || (atoi(val) > 0 && atoi(val) < FW_SEMIBOLD)) {
                p->bold = -1;
            }
        } else if (bnet_str_ieq(name, "font-style")) {
            if (bnet_str_ieq(val, "italic") || bnet_str_ieq(val, "oblique")) {
                p->italic = 1;
            } else if (bnet_str_ieq(val, "normal")) {
                p->italic = -1;
            }
        } else if (bnet_str_ieq(name, "text-decoration") ||
                   bnet_str_ieq(name, "text-decoration-line")) {
            if (bnet_str_icontains(val, "underline")) {
                p->underline = 1;
            } else if (bnet_str_icontains(val, "line-through")) {
                p->strike = 1;
            } else if (bnet_str_ieq(val, "none")) {
                p->underline = -1;
            }
        }
    }
}

static void css_merge(CssProps *dst, const CssProps *src)
{
    if (src->display_none > 0) {
        dst->display_none = 1;
    } else if (src->display_none < 0) {
        dst->display_none = 0;
    }

    if (src->has_fg) {
        dst->has_fg = 1;
        dst->fg = src->fg;
    }

    if (src->has_bg) {
        dst->has_bg = 1;
        dst->bg = src->bg;
    }

    if (src->align) {
        dst->align = src->align;
    }

    if (src->bold) {
        dst->bold = src->bold;
    }

    if (src->italic) {
        dst->italic = src->italic;
    }

    if (src->underline) {
        dst->underline = src->underline;
    }

    if (src->strike) {
        dst->strike = src->strike;
    }
}

static void css_parse_sheet(CssSheet *sh, const char *s, const char *end)
{
    while (s < end && sh->nrules < MAX_CSS_RULES) {
        /* Skip whitespace and comments */
        while (s < end) {
            if (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
                s++;
                continue;
            }

            if (s + 1 < end && s[0] == '/' && s[1] == '*') {
                s += 2;
                while (s + 1 < end && !(s[0] == '*' && s[1] == '/')) {
                    s++;
                }

                if (s + 1 < end) {
                    s += 2;
                }

                continue;
            }

            break;
        }

        if (s >= end) {
            break;
        }

        if (*s == '@') {
            /* Skip @media / @keyframes / @import / @font-face cleanly */
            while (s < end && *s != '{' && *s != ';') {
                s++;
            }

            if (s < end && *s == ';') {
                s++;
                continue;
            }

            if (s < end && *s == '{') {
                int depth = 1;
                s++;
                while (s < end && depth > 0) {
                    if (*s == '{') {
                        depth++;
                    } else if (*s == '}') {
                        depth--;
                    }

                    s++;
                }
            }

            continue;
        }

        const char *sel_s = s;
        while (s < end && *s != '{') {
            s++;
        }

        if (s >= end) {
            break;
        }

        const char *sel_e = s++;
        const char *blk_s = s;
        while (s < end && *s != '}') {
            s++;
        }
        const char *blk_e = s;

        if (s < end) {
            s++;
        }

        CssProps decl;
        memset(&decl, 0, sizeof decl);
        css_parse_decls(blk_s, blk_e, &decl);

        if (!decl.display_none && !decl.has_fg && !decl.has_bg && !decl.align && !decl.bold &&
            !decl.italic && !decl.underline && !decl.strike) {
            continue;
        }

        /* Split comma-separated selectors; accept simple tag / .cls / #id / tag.cls */
        const char *p = sel_s;
        while (p < sel_e && sh->nrules < MAX_CSS_RULES) {
            while (p < sel_e &&
                   (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',')) {
                p++;
            }
            const char *q = p;
            while (q < sel_e && *q != ',') {
                q++;
            }
            const char *qe = q;
            while (qe > p &&
                   (qe[-1] == ' ' || qe[-1] == '\t' || qe[-1] == '\r' || qe[-1] == '\n')) {
                qe--;
            }
            /* Skip complex combinators (space, >, +, ~, :, [) */
            int simple = (qe > p);
            for (const char *c = p; c < qe; c++) {
                if (*c == ' ' || *c == '>' || *c == '+' || *c == '~' || *c == ':' || *c == '[' ||
                    *c == '*') {
                    simple = 0;
                    break;
                }
            }

            if (simple) {
                CssRule r;
                memset(&r, 0, sizeof r);
                r.p = decl;
                const char *dot = NULL, *hash = NULL;
                for (const char *c = p; c < qe; c++) {
                    if (*c == '.' && !dot) {
                        dot = c;
                    } else if (*c == '#' && !hash) {
                        hash = c;
                    }
                }

                if (hash) {
                    size_t tl = (size_t)(hash - p), il = (size_t)(qe - hash - 1);
                    if (tl < sizeof r.tag) {
                        memcpy(r.tag, p, tl);
                        r.tag[tl] = 0;
                    }

                    if (il > 0 && il < sizeof r.id) {
                        memcpy(r.id, hash + 1, il);
                        r.id[il] = 0;
                    }
                } else if (dot) {
                    size_t tl = (size_t)(dot - p), cl = (size_t)(qe - dot - 1);
                    if (tl < sizeof r.tag) {
                        memcpy(r.tag, p, tl);
                        r.tag[tl] = 0;
                    }

                    if (cl > 0 && cl < sizeof r.cls) {
                        memcpy(r.cls, dot + 1, cl);
                        r.cls[cl] = 0;
                    }
                } else {
                    size_t tl = (size_t)(qe - p);
                    if (tl > 0 && tl < sizeof r.tag) {
                        memcpy(r.tag, p, tl);
                        r.tag[tl] = 0;
                    }
                }

                if (r.tag[0] || r.cls[0] || r.id[0]) {
                    sh->rules[sh->nrules++] = r;
                }
            }

            p = q;
        }
    }
}

static int class_list_has(const char *cls_attr, const char *want)
{
    size_t wl = strlen(want);
    const char *p = cls_attr;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        const char *s = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            p++;
        }

        if ((size_t)(p - s) == wl) {
            size_t i;
            for (i = 0; i < wl; i++) {
                if (bnet_ch_lo((unsigned char)s[i]) != bnet_ch_lo((unsigned char)want[i])) {
                    break;
                }
            }

            if (i == wl) {
                return 1;
            }
        }
    }
    return 0;
}

static void css_match(const CssSheet *sh, const char *tag, const char *cls, const char *id,
                      const char *inline_style, CssProps *out)
{
    memset(out, 0, sizeof *out);
    for (int i = 0; i < sh->nrules; i++) {
        const CssRule *r = &sh->rules[i];
        if (r->tag[0] && !bnet_str_ieq(r->tag, tag)) {
            continue;
        }

        if (r->cls[0] && (!cls || !cls[0] || !class_list_has(cls, r->cls))) {
            continue;
        }

        if (r->id[0] && (!id || !id[0] || !bnet_str_ieq(r->id, id))) {
            continue;
        }

        css_merge(out, &r->p);
    }

    if (inline_style && inline_style[0]) {
        css_parse_decls(inline_style, inline_style + strlen(inline_style), out);
    }
}

/* ------------------------------------------------------------------ HTML entities & UTF-8 */

static int decode_entity(const char *s, char *out, int out_cap)
{
    const char *semi = NULL;
    for (int i = 1; i < 12 && s[i]; i++) {
        if (s[i] == ';') {
            semi = s + i;
            break;
        }

        if (s[i] == ' ' || s[i] == '<' || s[i] == '&') {
            break;
        }
    }

    if (!semi) {
        out[0] = '&';
        out[1] = 0;
        return 1;
    }

    int n = (int)(semi - s - 1);
    char ent[16];

    if (n <= 0 || n >= (int)sizeof ent) {
        out[0] = '&';
        out[1] = 0;
        return 1;
    }

    memcpy(ent, s + 1, (size_t)n);
    ent[n] = 0;

    if (ent[0] == '#') {
        unsigned long cp = (ent[1] == 'x' || ent[1] == 'X') ? strtoul(ent + 2, NULL, 16)
                                                            : strtoul(ent + 1, NULL, 10);
        if (cp >= 32 && cp < 127) {
            out[0] = (char)cp;
            out[1] = 0;
        } else if (cp == 160) {
            out[0] = ' ';
            out[1] = 0;
        } else if (cp >= 161 && cp <= 255) {
            out[0] = (char)cp;
            out[1] = 0;
        } else if (cp == 8211 || cp == 8212 || cp == 8722) {
            out[0] = '-';
            out[1] = 0;
        } else if (cp == 8216 || cp == 8217 || cp == 8242) {
            out[0] = '\'';
            out[1] = 0;
        } else if (cp == 8220 || cp == 8221 || cp == 8243) {
            out[0] = '"';
            out[1] = 0;
        } else if (cp == 8226 || cp == 9679) {
            out[0] = '*';
            out[1] = 0;
        } else if (cp == 8230 && out_cap >= 4) {
            strcpy(out, "...");
        } else if (cp == 8594 && out_cap >= 3) {
            strcpy(out, "->");
        } else if (cp == 8592 && out_cap >= 3) {
            strcpy(out, "<-");
        } else if (cp == 8364 && out_cap >= 4) {
            strcpy(out, "EUR");
        } else if (cp == 8482 && out_cap >= 3) {
            strcpy(out, "TM");
        } else if ((cp >= 0x200B && cp <= 0x200F) || cp == 0xFEFF) {
            out[0] = 0;
        } else {
            out[0] = ' ';
            out[1] = 0;
        }

        return n + 2;
    }

    static const struct {
        const char *k;
        const char *v;
    } k_ents[] = {{"amp", "&"},       {"lt", "<"},        {"gt", ">"},        {"quot", "\""},
                  {"apos", "'"},      {"nbsp", " "},      {"ensp", " "},      {"emsp", " "},
                  {"thinsp", " "},    {"mdash", "-"},     {"ndash", "-"},     {"minus", "-"},
                  {"shy", ""},        {"lsquo", "'"},     {"rsquo", "'"},     {"sbquo", "'"},
                  {"prime", "'"},     {"ldquo", "\""},    {"rdquo", "\""},    {"bdquo", "\""},
                  {"Prime", "\""},    {"copy", "(c)"},    {"reg", "(R)"},     {"trade", "TM"},
                  {"bull", "*"},      {"middot", "*"},    {"hellip", "..."},  {"laquo", "<<"},
                  {"raquo", ">>"},    {"lsaquo", "<"},    {"rsaquo", ">"},    {"rarr", "->"},
                  {"larr", "<-"},     {"uarr", "^"},      {"darr", "v"},      {"harr", "<->"},
                  {"euro", "EUR"},    {"pound", "\xA3"},  {"yen", "\xA5"},    {"cent", "\xA2"},
                  {"times", "\xD7"},  {"divide", "\xF7"}, {"plusmn", "\xB1"}, {"deg", "\xB0"},
                  {"sect", "\xA7"},   {"para", "\xB6"},   {"frac12", "\xBD"}, {"frac14", "\xBC"},
                  {"frac34", "\xBE"}, {"ne", "!="},       {"le", "<="},       {"ge", ">="},
                  {"infin", "inf"},   {"check", "*"},     {"cross", "x"},     {"hearts", "<3"},
                  {"eacute", "\xE9"}, {"egrave", "\xE8"}, {"ecirc", "\xEA"},  {"euml", "\xEB"},
                  {"aacute", "\xE1"}, {"agrave", "\xE0"}, {"acirc", "\xE2"},  {"auml", "\xE4"},
                  {"aring", "\xE5"},  {"iacute", "\xED"}, {"igrave", "\xEC"}, {"icirc", "\xEE"},
                  {"iuml", "\xEF"},   {"oacute", "\xF3"}, {"ograve", "\xF2"}, {"ocirc", "\xF4"},
                  {"ouml", "\xF6"},   {"uacute", "\xFA"}, {"ugrave", "\xF9"}, {"ucirc", "\xFB"},
                  {"uuml", "\xFC"},   {"ntilde", "\xF1"}, {"ccedil", "\xE7"}, {"szlig", "\xDF"},
                  {"Eacute", "\xC9"}, {"Auml", "\xC4"},   {"Ouml", "\xD6"},   {"Uuml", "\xDC"}};
    for (int i = 0; i < (int)(sizeof k_ents / sizeof k_ents[0]); i++) {
        if (strcmp(ent, k_ents[i].k) == 0) {
            scpy(out, k_ents[i].v, out_cap);
            return n + 2;
        }
    }

    /* Case-insensitive fallback for common ASCII-named entities */
    if (bnet_str_ieq(ent, "amp")) {
        scpy(out, "&", out_cap);
        return n + 2;
    }

    if (bnet_str_ieq(ent, "lt")) {
        scpy(out, "<", out_cap);
        return n + 2;
    }

    if (bnet_str_ieq(ent, "gt")) {
        scpy(out, ">", out_cap);
        return n + 2;
    }

    if (bnet_str_ieq(ent, "quot")) {
        scpy(out, "\"", out_cap);
        return n + 2;
    }

    if (bnet_str_ieq(ent, "nbsp")) {
        scpy(out, " ", out_cap);
        return n + 2;
    }

    out[0] = '&';
    out[1] = 0;
    return 1;
}

static int text_char(const char **pp, const char *end, char *out)
{
    const unsigned char *s = (const unsigned char *)*pp;
    unsigned c = s[0], cp = c;

    int need = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 ? 1 : 0, used = 1;
    if (need && c <= 0xF4 && need < (int)(end - *pp)) {
        unsigned v = c & (0x3Fu >> need);
        int i;
        for (i = 1; i <= need && (s[i] & 0xC0) == 0x80; i++) {
            v = v << 6 | (s[i] & 0x3Fu);
        }

        if (i > need) {
            cp = v;
            used = need + 1;
        }
    }

    *pp += used;

    if (cp == 0xA0) {
        return -1;
    }

    if (cp >= 0xA1 && cp <= 0xFF) {
        out[0] = (char)cp;
        return 1;
    }

    if (cp == 0x85 || cp == 0x2026) {
        out[0] = out[1] = out[2] = '.';
        return 3;
    }

    if (cp == 0x91 || cp == 0x92 || cp == 0x2018 || cp == 0x2019 || cp == 0x201A || cp == 0x2032) {
        out[0] = '\'';
        return 1;
    }

    if (cp == 0x93 || cp == 0x94 || cp == 0x201C || cp == 0x201D || cp == 0x201E || cp == 0x2033) {
        out[0] = '"';
        return 1;
    }

    if (cp == 0x96 || cp == 0x97 || (cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212) {
        out[0] = '-';
        return 1;
    }

    if (cp == 0x2022 || cp == 0x25CF || cp == 0x25AA || cp == 0x25B8) {
        out[0] = '*';
        return 1;
    }

    if (cp == 0x2192) {
        out[0] = '-';
        out[1] = '>';
        return 2;
    }

    if (cp == 0x2190) {
        out[0] = '<';
        out[1] = '-';
        return 2;
    }

    if (cp == 0x20AC) {
        out[0] = 'E';
        out[1] = 'U';
        out[2] = 'R';
        return 3;
    }

    if (cp == 0x2122) {
        out[0] = 'T';
        out[1] = 'M';
        return 2;
    }

    if ((cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x3000) {
        out[0] = ' ';
        return 1;
    }

    if ((cp >= 0x200B && cp <= 0x200F) || cp == 0xFEFF || cp == 0x2060) {
        return 0;
    }

    out[0] = '?';
    return 1;
}

static int get_attr(const char *s, const char *end, const char *attr, char *out, size_t cap)
{
    size_t al = strlen(attr);
    out[0] = 0;
    while (s < end) {
        while (s < end && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == '/')) {
            s++;
        }
        const char *ns = s;
        while (s < end && *s != '=' && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n' &&
               *s != '>') {
            s++;
        }
        size_t nl = (size_t)(s - ns);
        while (s < end && (*s == ' ' || *s == '\t')) {
            s++;
        }
        const char *vs = NULL, *ve = NULL;
        int has_eq = 0;

        if (s < end && *s == '=') {
            has_eq = 1;
            s++;
            while (s < end && (*s == ' ' || *s == '\t')) {
                s++;
            }

            if (s < end && (*s == '"' || *s == '\'')) {
                char q = *s++;
                vs = s;
                while (s < end && *s != q) {
                    s++;
                }
                ve = s;

                if (s < end && *s == q) {
                    s++;
                }
            } else {
                vs = s;
                while (s < end && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n' &&
                       *s != '>') {
                    s++;
                }
                ve = s;
            }
        }

        if (nl == al) {
            size_t i;
            for (i = 0; i < al; i++) {
                if (bnet_ch_lo((unsigned char)ns[i]) != bnet_ch_lo((unsigned char)attr[i])) {
                    break;
                }
            }

            if (i == al) {
                if (!has_eq) {
                    scpy(out, "1", (int)cap);
                    return 1;
                }

                size_t j = 0;
                const char *p = vs;
                while (p < ve && j + 4 < cap) {
                    if (*p == '&') {
                        char dec[8];
                        int c = decode_entity(p, dec, sizeof dec);

                        int dl = (int)strlen(dec);
                        if (j + (size_t)dl < cap) {
                            memcpy(out + j, dec, (size_t)dl);
                            j += (size_t)dl;
                        }

                        p += c;
                    } else {
                        out[j++] = *p++;
                    }
                }
                out[j] = 0;
                return 1;
            }
        }
    }
    return 0;
}

void bdoc_html_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 6 < cap; in++) {
        if (*in == '&') {
            memcpy(out + o, "&amp;", 5);
            o += 5;
        } else if (*in == '<') {
            memcpy(out + o, "&lt;", 4);
            o += 4;
        } else if (*in == '>') {
            memcpy(out + o, "&gt;", 4);
            o += 4;
        } else if (*in == '"') {
            memcpy(out + o, "&quot;", 6);
            o += 6;
        } else {
            out[o++] = *in;
        }
    }
    out[o] = 0;
}

/* ------------------------------------------------------------------ layout engine */

#define MAX_STYLE_STACK 64

typedef struct StyleFrame {
    char tag[20];
    int hidden;
    int bold_d, italic_d, u_d, strike_d, mark_d, small_d, code_d;
    int has_fg, has_bg;
    COLORREF prev_fg, prev_bg;
    int prev_align;
} StyleFrame;

typedef struct LayoutCtx {
    DocState *doc;
    HDC dc;
    const DocFonts *fonts;
    int dump_mode;
    char base_url[BNET_MAX_URL];

    int left_x, right_x;
    int x, y;
    int line_h;
    int line_start_run;
    int at_line_start;
    int need_space;
    int block_margin;

    /* Nesting counters */
    int bold, italic, underl, strike, mark, small_c, code, pre;
    int heading; /* 0, 1, 2, 3 */
    int link_idx;
    int quote_depth;
    int list_depth;
    int list_ol[8];
    int list_num[8];
    int cur_form;
    int nav_depth;
    int nav_links;
    int hidden_depth;

    /* Active CSS colors & align */
    int has_fg, has_bg;
    COLORREF fg, bg;
    int align; /* 0/1=left, 2=center, 3=right */

    /* Active <pre> box tracking */
    int pre_bg_run;
    int pre_start_y;

    StyleFrame stack[MAX_STYLE_STACK];
    int sp;
    CssSheet sheet;
} LayoutCtx;

static int lc_style(const LayoutCtx *lc)
{
    if (lc->pre) {
        return ST_PRE;
    }

    if (lc->heading == 1) {
        return ST_H1;
    }

    if (lc->heading == 2) {
        return ST_H2;
    }

    if (lc->heading >= 3) {
        return ST_H3;
    }

    if (lc->code) {
        return ST_CODE;
    }

    if (lc->link_idx >= 0) {
        return ST_LINK;
    }

    if (lc->bold > 0) {
        return ST_BOLD;
    }

    if (lc->italic > 0) {
        return ST_ITALIC;
    }

    if (lc->small_c > 0) {
        return ST_SMALL;
    }

    return ST_BODY;
}

static unsigned lc_flags(const LayoutCtx *lc)
{
    unsigned fl = 0;

    if (lc->underl > 0) {
        fl |= RF_UNDERLINE;
    }

    if (lc->strike > 0) {
        fl |= RF_STRIKE;
    }

    if (lc->mark > 0) {
        fl |= RF_MARK;
    }

    if (lc->has_fg) {
        fl |= RF_HAS_FG;
    }

    if (lc->has_bg) {
        fl |= RF_HAS_BG;
    }

    return fl;
}

static void lc_align_line(LayoutCtx *lc)
{
    if (lc->dump_mode || lc->align <= 1 || lc->line_start_run >= lc->doc->nruns) {
        return;
    }

    int max_x = lc->left_x;
    for (int i = lc->line_start_run; i < lc->doc->nruns; i++) {
        Run *r = &lc->doc->runs[i];
        if (r->style == ST_QUOTE_BAR || r->style == ST_PRE_BG || r->style == ST_BOX_BG ||
            r->style == ST_BOX_BORDER) {
            continue;
        }

        if (r->x + r->w > max_x) {
            max_x = r->x + r->w;
        }
    }

    int slack = lc->right_x - max_x;
    if (slack <= 4) {
        return;
    }

    int dx = (lc->align == 2) ? (slack / 2) : slack;
    for (int i = lc->line_start_run; i < lc->doc->nruns; i++) {
        Run *r = &lc->doc->runs[i];
        if (r->style == ST_QUOTE_BAR || r->style == ST_PRE_BG || r->style == ST_BOX_BG ||
            r->style == ST_BOX_BORDER) {
            continue;
        }

        r->x += dx;
    }
}

static void lc_newline(LayoutCtx *lc, int extra_gap)
{
    if (!lc->at_line_start) {
        lc_align_line(lc);
        int lh = lc->line_h ? lc->line_h : bdoc_line_h_for_style(lc->fonts, ST_BODY);

        if (lc->quote_depth > 0 && !lc->dump_mode) {
            add_run_ex(lc->doc, lc->left_x - 10, lc->y, 3, lh, ST_QUOTE_BAR, 0, 0, 0, -1, -1, -1,
                       -1, NULL, 0);
        }

        lc->y += lh;
        lc->x = lc->left_x;
        lc->line_h = 0;
        lc->line_start_run = lc->doc->nruns;
        lc->at_line_start = 1;
        lc->need_space = 0;
        lc->block_margin = 0;
    }

    if (extra_gap > lc->block_margin) {
        lc->y += extra_gap - lc->block_margin;
        lc->block_margin = extra_gap;
    }
}

static void lc_emit_word(LayoutCtx *lc, const char *word, int wlen, int style)
{
    if (wlen <= 0) {
        return;
    }

    HFONT f = bdoc_font_for_style(lc->fonts, style);
    int lh = bdoc_line_h_for_style(lc->fonts, style);
    int sp_w = lc->need_space ? bdoc_measure_text(lc->dc, f, " ", 1) : 0;
    int ww = bdoc_measure_text(lc->dc, f, word, wlen);
    unsigned fl = lc_flags(lc);

    if (!lc->at_line_start && lc->x + sp_w + ww > lc->right_x) {
        lc_newline(lc, 0);
        sp_w = 0;
    }

    int max_w = lc->right_x - lc->left_x;
    if (max_w < 40) {
        max_w = 40;
    }

    if (ww > max_w && wlen > 1) {
        int off = 0;
        while (off < wlen) {
            int rem = wlen - off, fit = 1;
            while (fit < rem && bdoc_measure_text(lc->dc, f, word + off, fit + 1) <= max_w) {
                fit++;
            }
            int fw = bdoc_measure_text(lc->dc, f, word + off, fit);
            add_run_ex(lc->doc, lc->x, lc->y, fw, lh, style, fl, lc->fg, lc->bg, lc->link_idx, -1,
                       -1, -1, word + off, fit);
            lc->x += fw;

            if (lh > lc->line_h) {
                lc->line_h = lh;
            }

            lc->at_line_start = 0;
            lc->block_margin = 0;
            off += fit;

            if (off < wlen) {
                lc_newline(lc, 0);
            }
        }
        lc->need_space = 0;
        return;
    }

    /* Merge with preceding run on the same line when style/flags/link match */
    if (!lc->at_line_start && lc->doc->nruns > 0) {
        Run *prev = &lc->doc->runs[lc->doc->nruns - 1];
        if (prev->y == lc->y && prev->style == style && prev->flags == fl && prev->fg == lc->fg &&
            prev->bg == lc->bg && prev->link_idx == lc->link_idx && prev->form_idx < 0 &&
            prev->ctrl_idx < 0 && prev->img_idx < 0 && prev->len > 0 &&
            prev->x + prev->w == lc->x &&
            prev->text_off + (size_t)prev->len == lc->doc->arena_len) {
            if (sp_w > 0) {
                arena_append(lc->doc, " ", 1);
                prev->len += 1;
                prev->w += sp_w;
                lc->x += sp_w;
            }

            arena_append(lc->doc, word, wlen);
            prev->len += wlen;
            prev->w += ww;
            lc->x += ww;

            if (lh > prev->h) {
                prev->h = lh;
            }

            if (lh > lc->line_h) {
                lc->line_h = lh;
            }

            lc->need_space = 0;
            return;
        }
    }

    lc->x += sp_w;
    add_run_ex(lc->doc, lc->x, lc->y, ww, lh, style, fl, lc->fg, lc->bg, lc->link_idx, -1, -1, -1,
               word, wlen);
    lc->x += ww;

    if (lh > lc->line_h) {
        lc->line_h = lh;
    }

    lc->at_line_start = 0;
    lc->need_space = 0;
    lc->block_margin = 0;
}

static void lc_emit_text(LayoutCtx *lc, const char *s, const char *end)
{
    if (lc->hidden_depth > 0) {
        return;
    }

    int style = lc_style(lc);

    if (lc->pre) {
        char line[1024];
        int ll = 0;
        while (s < end) {
            if (*s == '\r') {
                s++;
                continue;
            }

            if (*s == '\n') {
                if (ll > 0) {
                    int w =
                        bdoc_measure_text(lc->dc, bdoc_font_for_style(lc->fonts, ST_PRE), line, ll);
                    int lh = bdoc_line_h_for_style(lc->fonts, ST_PRE);
                    add_run_ex(lc->doc, lc->x, lc->y, w, lh, ST_PRE, lc_flags(lc), lc->fg, lc->bg,
                               lc->link_idx, -1, -1, -1, line, ll);
                    lc->x += w;

                    if (lh > lc->line_h) {
                        lc->line_h = lh;
                    }

                    lc->at_line_start = 0;
                    ll = 0;
                }

                lc_newline(lc, 0);
                s++;
                continue;
            }

            if (*s == '&') {
                char dec[8];
                int c = decode_entity(s, dec, sizeof dec);
                for (int i = 0; dec[i] && ll < (int)sizeof line - 1; i++) {
                    line[ll++] = dec[i];
                }
                s += c;
            } else if (*s == '\t') {
                int sp = 4 - (ll & 3);
                while (sp-- && ll < (int)sizeof line - 1) {
                    line[ll++] = ' ';
                }
                s++;
            } else if ((unsigned char)*s >= 0x80) {
                char dec[4];

                int k = text_char(&s, end, dec);
                if (k < 0) {
                    if (ll < (int)sizeof line - 1) {
                        line[ll++] = ' ';
                    }
                } else {
                    for (int i = 0; i < k && ll < (int)sizeof line - 1; i++) {
                        line[ll++] = dec[i];
                    }
                }
            } else {
                if (ll < (int)sizeof line - 1) {
                    line[ll++] = *s;
                }

                s++;
            }
        }

        if (ll > 0) {
            int w = bdoc_measure_text(lc->dc, bdoc_font_for_style(lc->fonts, ST_PRE), line, ll);
            int lh = bdoc_line_h_for_style(lc->fonts, ST_PRE);
            add_run_ex(lc->doc, lc->x, lc->y, w, lh, ST_PRE, lc_flags(lc), lc->fg, lc->bg,
                       lc->link_idx, -1, -1, -1, line, ll);
            lc->x += w;

            if (lh > lc->line_h) {
                lc->line_h = lh;
            }

            lc->at_line_start = 0;
        }

        return;
    }

    char word[512];
    int wl = 0;
    while (s < end) {
        unsigned char ch = (unsigned char)*s;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (wl > 0) {
                lc_emit_word(lc, word, wl, style);
                wl = 0;
            }

            if (!lc->at_line_start) {
                lc->need_space = 1;
            }

            s++;
        } else if (ch == '&') {
            char dec[8];
            int c = decode_entity(s, dec, sizeof dec);
            for (int i = 0; dec[i]; i++) {
                if (dec[i] == ' ') {
                    if (wl > 0) {
                        lc_emit_word(lc, word, wl, style);
                        wl = 0;
                    }

                    if (!lc->at_line_start) {
                        lc->need_space = 1;
                    }
                } else if (wl < (int)sizeof word - 1) {
                    word[wl++] = dec[i];
                }
            }
            s += c;
        } else if (ch >= 0x80) {
            char dec[4];

            int k = text_char(&s, end, dec);
            if (k < 0) {
                if (wl > 0) {
                    lc_emit_word(lc, word, wl, style);
                    wl = 0;
                }

                if (!lc->at_line_start) {
                    lc->need_space = 1;
                }
            } else {
                for (int i = 0; i < k && wl < (int)sizeof word - 1; i++) {
                    word[wl++] = dec[i];
                }
            }
        } else {
            if (wl < (int)sizeof word - 1) {
                word[wl++] = (char)ch;
            }

            s++;
        }
    }

    if (wl > 0) {
        lc_emit_word(lc, word, wl, style);
    }
}

/* Forward decl for table cell recursive layout */
static void layout_html_range(LayoutCtx *lc, const char *p, const char *end);

/* ------------------------------------------------------------------ HTML table layout */

#define MAX_TBL_COLS 16
#define MAX_TBL_ROWS 128

typedef struct TblCell {
    const char *s, *e;
    int is_th;
    int colspan;
} TblCell;

typedef struct TblRow {
    TblCell cells[MAX_TBL_COLS];
    int ncells;
} TblRow;

static const char *find_matching_close(const char *p, const char *end, const char *tag_name)
{
    size_t tl = strlen(tag_name);
    int depth = 1;
    while (p < end) {
        if (*p != '<') {
            p++;
            continue;
        }

        if (p + 3 < end && p[1] == '!' && p[2] == '-' && p[3] == '-') {
            const char *ce = strstr(p + 4, "-->");
            p = (ce && ce < end) ? ce + 3 : end;
            continue;
        }

        const char *ts = p + 1;
        int closing = 0;

        if (ts < end && *ts == '/') {
            closing = 1;
            ts++;
        }

        const char *ns = ts;
        while (ts < end && ((*ts >= 'A' && *ts <= 'Z') || (*ts >= 'a' && *ts <= 'z') ||
                            (*ts >= '0' && *ts <= '9'))) {
            ts++;
        }
        const char *te = ts;
        while (te < end && *te != '>') {
            te++;
        }

        if (te < end) {
            te++;
        }

        if ((size_t)(ts - ns) == tl) {
            size_t i;
            for (i = 0; i < tl; i++) {
                if (bnet_ch_lo((unsigned char)ns[i]) != bnet_ch_lo((unsigned char)tag_name[i])) {
                    break;
                }
            }

            if (i == tl) {
                if (closing) {
                    if (--depth == 0) {
                        return p;
                    }
                } else {
                    depth++;
                }
            }
        }

        p = te;
    }
    return end;
}

static void layout_table(LayoutCtx *lc, const char *ts, const char *te)
{
    TblRow *rows = (TblRow *)calloc(MAX_TBL_ROWS, sizeof(TblRow));
    if (!rows) {
        return;
    }

    int nrows = 0, ncols = 0;

    /* Scan top-level <tr> / <th> / <td> (ignoring nested <table>) */
    const char *p = ts;
    int tbl_depth = 0;
    int in_tr = 0, in_cell = 0;
    while (p < te) {
        if (*p != '<') {
            p++;
            continue;
        }

        if (p + 3 < te && p[1] == '!' && p[2] == '-' && p[3] == '-') {
            const char *ce = strstr(p + 4, "-->");
            p = (ce && ce < te) ? ce + 3 : te;
            continue;
        }

        const char *q = p + 1;
        int closing = 0;

        if (q < te && *q == '/') {
            closing = 1;
            q++;
        }

        const char *ns = q;
        while (q < te &&
               ((*q >= 'A' && *q <= 'Z') || (*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9'))) {
            q++;
        }
        char tname[20];

        size_t nl = (size_t)(q - ns);
        if (nl >= sizeof tname) {
            nl = sizeof tname - 1;
        }

        for (size_t i = 0; i < nl; i++) {
            tname[i] = (char)bnet_ch_lo((unsigned char)ns[i]);
        }
        tname[nl] = 0;
        const char *attr_s = q;
        while (q < te && *q != '>') {
            q++;
        }
        const char *attr_e = q;
        const char *after = (q < te) ? q + 1 : te;

        if (strcmp(tname, "table") == 0) {
            if (!closing) {
                tbl_depth++;
            } else if (tbl_depth > 0) {
                tbl_depth--;
            }
        } else if (tbl_depth == 0) {
            if (strcmp(tname, "tr") == 0) {
                if (!closing) {
                    if (in_cell && nrows > 0) {
                        rows[nrows - 1].cells[rows[nrows - 1].ncells - 1].e = p;
                        in_cell = 0;
                    }

                    if (nrows < MAX_TBL_ROWS) {
                        rows[nrows].ncells = 0;
                        nrows++;
                        in_tr = 1;
                    }
                } else {
                    if (in_cell && nrows > 0) {
                        rows[nrows - 1].cells[rows[nrows - 1].ncells - 1].e = p;
                        in_cell = 0;
                    }

                    in_tr = 0;
                }
            } else if (strcmp(tname, "td") == 0 || strcmp(tname, "th") == 0) {
                if (!closing) {
                    if (!in_tr && nrows < MAX_TBL_ROWS) {
                        rows[nrows++].ncells = 0;
                        in_tr = 1;
                    }

                    if (in_cell && nrows > 0) {
                        rows[nrows - 1].cells[rows[nrows - 1].ncells - 1].e = p;
                    }

                    if (nrows > 0 && rows[nrows - 1].ncells < MAX_TBL_COLS) {
                        TblCell *c = &rows[nrows - 1].cells[rows[nrows - 1].ncells++];
                        c->s = after;
                        c->e = te;
                        c->is_th = (tname[1] == 'h');
                        char cs_a[16];

                        c->colspan =
                            get_attr(attr_s, attr_e, "colspan", cs_a, sizeof cs_a) ? atoi(cs_a) : 1;
                        if (c->colspan < 1) {
                            c->colspan = 1;
                        }

                        in_cell = 1;
                    }
                } else if (in_cell && nrows > 0) {
                    rows[nrows - 1].cells[rows[nrows - 1].ncells - 1].e = p;
                    in_cell = 0;
                }
            }
        }

        p = after;
    }

    if (in_cell && nrows > 0) {
        rows[nrows - 1].cells[rows[nrows - 1].ncells - 1].e = te;
    }

    for (int r = 0; r < nrows; r++) {
        int cols_r = 0;
        for (int c = 0; c < rows[r].ncells; c++) {
            cols_r += rows[r].cells[c].colspan;
        }

        if (cols_r > ncols) {
            ncols = cols_r;
        }
    }

    if (ncols <= 0 || nrows <= 0) {
        free(rows);
        return;
    }

    if (ncols > MAX_TBL_COLS) {
        ncols = MAX_TBL_COLS;
    }

    lc_newline(lc, lc->dump_mode ? 6 : 10);

    if (lc->dump_mode) {
        /* Clean plain-text table rows for --dump */
        for (int r = 0; r < nrows; r++) {
            for (int c = 0; c < rows[r].ncells; c++) {
                if (c > 0) {
                    lc_emit_word(lc, "|", 1, ST_BODY), lc->need_space = 1;
                }

                if (rows[r].cells[c].is_th) {
                    lc->bold++;
                }

                layout_html_range(lc, rows[r].cells[c].s, rows[r].cells[c].e);

                if (rows[r].cells[c].is_th) {
                    lc->bold--;
                }

                if (!lc->at_line_start) {
                    lc->need_space = 1;
                }
            }
            lc_newline(lc, 0);
        }
        lc_newline(lc, 6);
        free(rows);
        return;
    }

    /* Estimate proportional column widths from text length */
    int avail = lc->right_x - lc->left_x;
    if (avail < 80) {
        avail = 80;
    }

    int col_score[MAX_TBL_COLS];
    for (int c = 0; c < ncols; c++) {
        col_score[c] = 8;
    }
    for (int r = 0; r < nrows; r++) {
        int col = 0;
        for (int c = 0; c < rows[r].ncells && col < ncols; c++) {
            int sp = rows[r].cells[c].colspan;
            if (sp == 1) {
                int tlen = 0, in_t = 0;
                for (const char *q = rows[r].cells[c].s; q < rows[r].cells[c].e && tlen < 80; q++) {
                    if (*q == '<') {
                        in_t = 1;
                    } else if (*q == '>') {
                        in_t = 0;
                    } else if (!in_t && (unsigned char)*q > ' ') {
                        tlen++;
                    }
                }

                if (tlen + 4 > col_score[col]) {
                    col_score[col] = tlen + 4;
                }
            }

            col += sp;
        }
    }
    int tot_score = 0;
    for (int c = 0; c < ncols; c++) {
        tot_score += col_score[c];
    }
    int col_w[MAX_TBL_COLS], col_x[MAX_TBL_COLS];
    int cx = lc->left_x;
    for (int c = 0; c < ncols; c++) {
        int w = (avail * col_score[c]) / (tot_score ? tot_score : 1);
        if (w < 44) {
            w = 44;
        }

        if (c == ncols - 1) {
            w = lc->left_x + avail - cx;
        }

        if (w < 32) {
            w = 32;
        }

        col_x[c] = cx;
        col_w[c] = w;
        cx += w;
    }

    int pad_x = 8, pad_y = 5;
    int saved_lx = lc->left_x, saved_rx = lc->right_x;
    for (int r = 0; r < nrows; r++) {
        int row_y0 = lc->y;
        int row_h = lc->fonts->body_h + 2 * pad_y + 4;
        int bg_idx_start = lc->doc->nruns;
        /* Emit placeholder row background/border runs first so text draws on top */
        int col = 0;
        int cell_bg_run[MAX_TBL_COLS];
        for (int c = 0; c < rows[r].ncells && col < ncols; c++) {
            int sp = rows[r].cells[c].colspan;
            if (col + sp > ncols) {
                sp = ncols - col;
            }

            int cw = 0;
            for (int k = 0; k < sp; k++) {
                cw += col_w[col + k];
            }
            int idx = lc->doc->nruns;

            if (rows[r].cells[c].is_th) {
                add_run_ex(lc->doc, col_x[col], row_y0, cw, row_h, ST_BOX_BG, 0, 0, 0, -1, -1, -1,
                           -1, NULL, 0);
            }

            add_run_ex(lc->doc, col_x[col], row_y0, cw, row_h, ST_BOX_BORDER, 0, 0, 0, -1, -1, -1,
                       -1, NULL, 0);
            cell_bg_run[c] = idx;
            col += sp;
        }
        (void)bg_idx_start;

        col = 0;
        int max_y = row_y0 + row_h;
        for (int c = 0; c < rows[r].ncells && col < ncols; c++) {
            int sp = rows[r].cells[c].colspan;
            if (col + sp > ncols) {
                sp = ncols - col;
            }

            int cw = 0;
            for (int k = 0; k < sp; k++) {
                cw += col_w[col + k];
            }

            lc->left_x = col_x[col] + pad_x;

            lc->right_x = col_x[col] + cw - pad_x;
            if (lc->right_x < lc->left_x + 24) {
                lc->right_x = lc->left_x + 24;
            }

            lc->x = lc->left_x;
            lc->y = row_y0 + pad_y;
            lc->line_h = 0;
            lc->line_start_run = lc->doc->nruns;
            lc->at_line_start = 1;
            lc->need_space = 0;
            lc->block_margin = 0;

            if (rows[r].cells[c].is_th) {
                lc->bold++;
            }

            layout_html_range(lc, rows[r].cells[c].s, rows[r].cells[c].e);

            if (rows[r].cells[c].is_th) {
                lc->bold--;
            }

            lc_newline(lc, 0);

            if (lc->y + pad_y > max_y) {
                max_y = lc->y + pad_y;
            }

            col += sp;
        }
        int final_h = max_y - row_y0;
        col = 0;
        for (int c = 0; c < rows[r].ncells && col < ncols; c++) {
            int bi = cell_bg_run[c];
            if (bi >= 0 && bi < lc->doc->nruns) {
                lc->doc->runs[bi].h = final_h;
            }

            if (rows[r].cells[c].is_th && bi + 1 < lc->doc->nruns) {
                lc->doc->runs[bi + 1].h = final_h;
            }

            int sp = rows[r].cells[c].colspan;
            if (col + sp > ncols) {
                sp = ncols - col;
            }

            col += sp;
        }
        lc->y = max_y;

        if (max_y > lc->doc->doc_h) {
            lc->doc->doc_h = max_y;
        }
    }

    lc->left_x = saved_lx;
    lc->right_x = saved_rx;
    lc->x = lc->left_x;
    lc->at_line_start = 1;
    lc->line_start_run = lc->doc->nruns;
    lc->block_margin = 0;
    lc_newline(lc, 10);
    free(rows);
}

/* ------------------------------------------------------------------ HTML range walker */

static int is_void_tag(const char *t)
{
    static const char *const v[] = {"area",  "base", "br",   "col",   "embed",  "hr",    "img",
                                    "input", "link", "meta", "param", "source", "track", "wbr"};
    for (int i = 0; i < (int)(sizeof v / sizeof v[0]); i++) {
        if (strcmp(t, v[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static void lc_push_frame(LayoutCtx *lc, const char *tag, const CssProps *cp, int html_hidden)
{
    if (lc->sp >= MAX_STYLE_STACK) {
        return;
    }

    StyleFrame *f = &lc->stack[lc->sp++];
    memset(f, 0, sizeof *f);
    scpy(f->tag, tag, sizeof f->tag);
    f->prev_fg = lc->fg;
    f->has_fg = lc->has_fg;
    f->prev_bg = lc->bg;
    f->has_bg = lc->has_bg;
    f->prev_align = lc->align;

    if (html_hidden || cp->display_none > 0) {
        f->hidden = 1;
        lc->hidden_depth++;
    }

    if (cp->bold > 0) {
        f->bold_d = 1;
        lc->bold++;
    }

    if (cp->italic > 0) {
        f->italic_d = 1;
        lc->italic++;
    }

    if (cp->underline > 0) {
        f->u_d = 1;
        lc->underl++;
    }

    if (cp->strike > 0) {
        f->strike_d = 1;
        lc->strike++;
    }

    if (cp->has_fg) {
        lc->has_fg = 1;
        lc->fg = cp->fg;
    }

    if (cp->has_bg) {
        lc->has_bg = 1;
        lc->bg = cp->bg;
    }

    if (cp->align) {
        lc->align = cp->align;
    }
}

static void lc_pop_frame(LayoutCtx *lc, const char *tag)
{
    int idx = -1;
    for (int i = lc->sp - 1; i >= 0 && i >= lc->sp - 6; i--) {
        if (strcmp(lc->stack[i].tag, tag) == 0) {
            idx = i;
            break;
        }
    }

    if (idx < 0) {
        return;
    }

    while (lc->sp > idx) {
        StyleFrame *f = &lc->stack[--lc->sp];
        if (f->hidden && lc->hidden_depth > 0) {
            lc->hidden_depth--;
        }

        lc->bold -= f->bold_d;
        lc->italic -= f->italic_d;
        lc->underl -= f->u_d;
        lc->strike -= f->strike_d;
        lc->mark -= f->mark_d;
        lc->small_c -= f->small_d;
        lc->code -= f->code_d;
        lc->has_fg = f->has_fg;
        lc->fg = f->prev_fg;
        lc->has_bg = f->has_bg;
        lc->bg = f->prev_bg;
        lc->align = f->prev_align;
    }
}

static const char *find_raw_close(const char *p, const char *end, const char *tag_name)
{
    size_t tl = strlen(tag_name);
    while (p + 2 + tl <= end) {
        if (p[0] == '<' && p[1] == '/') {
            size_t i;
            for (i = 0; i < tl; i++) {
                if (bnet_ch_lo((unsigned char)p[2 + i]) != bnet_ch_lo((unsigned char)tag_name[i])) {
                    break;
                }
            }

            if (i == tl) {
                const char *after = p + 2 + tl;
                if (after >= end || *after == '>' || *after == ' ' || *after == '\t' ||
                    *after == '\r' || *after == '\n') {
                    return p;
                }
            }
        }

        p++;
    }
    return end;
}

static void layout_html_range(LayoutCtx *lc, const char *p, const char *end)
{
    int in_title = 0;
    int title_len = (int)strlen(lc->doc->page_title);

    while (p < end) {
        if (*p != '<') {
            const char *ts = p;
            while (p < end && *p != '<') {
                p++;
            }

            if (in_title) {
                for (const char *q = ts; q < p && title_len < 250;) {
                    if (*q == '&') {
                        char dec[8];
                        int c = decode_entity(q, dec, sizeof dec);
                        for (int i = 0; dec[i] && title_len < 250; i++) {
                            lc->doc->page_title[title_len++] = dec[i];
                        }
                        q += c;
                    } else {
                        char ch = (*q == '\r' || *q == '\n' || *q == '\t') ? ' ' : *q;
                        if (!(ch == ' ' &&
                              (title_len == 0 || lc->doc->page_title[title_len - 1] == ' '))) {
                            lc->doc->page_title[title_len++] = ch;
                        }

                        q++;
                    }
                }
                while (title_len > 0 && lc->doc->page_title[title_len - 1] == ' ') {
                    title_len--;
                }
                lc->doc->page_title[title_len] = 0;
            } else {
                lc_emit_text(lc, ts, p);
            }

            continue;
        }

        if (p + 3 < end && p[1] == '!' && p[2] == '-' && p[3] == '-') {
            const char *ce = strstr(p + 4, "-->");
            p = (ce && ce < end) ? ce + 3 : end;
            continue;
        }

        if (p + 1 < end && (p[1] == '!' || p[1] == '?')) {
            while (p < end && *p != '>') {
                p++;
            }

            if (p < end) {
                p++;
            }

            continue;
        }

        const char *t = p + 1;
        int closing = 0;

        if (t < end && *t == '/') {
            closing = 1;
            t++;
        }

        const char *ns = t;
        while (t < end &&
               ((*t >= 'A' && *t <= 'Z') || (*t >= 'a' && *t <= 'z') || (*t >= '0' && *t <= '9'))) {
            t++;
        }
        char tag[24];

        size_t nl = (size_t)(t - ns);
        if (nl >= sizeof tag) {
            nl = sizeof tag - 1;
        }

        for (size_t i = 0; i < nl; i++) {
            tag[i] = (char)bnet_ch_lo((unsigned char)ns[i]);
        }
        tag[nl] = 0;

        const char *attr_s = t;
        char in_q = 0;
        while (t < end && (in_q || *t != '>')) {
            if (!in_q && (*t == '"' || *t == '\'')) {
                in_q = *t;
            } else if (in_q && *t == in_q) {
                in_q = 0;
            }

            t++;
        }
        const char *attr_e = t;
        int self_close = (attr_e > attr_s && attr_e[-1] == '/') || is_void_tag(tag);
        p = (t < end) ? t + 1 : end;

        if (!tag[0]) {
            continue;
        }

        /* Raw-text / skipped subtrees */
        if (!closing && strcmp(tag, "style") == 0) {
            const char *se = find_raw_close(p, end, "style");
            css_parse_sheet(&lc->sheet, p, se);
            p = se;
            while (p < end && *p != '>') {
                p++;
            }

            if (p < end) {
                p++;
            }

            continue;
        }

        if (!closing && (strcmp(tag, "script") == 0 || strcmp(tag, "noscript") == 0 ||
                         strcmp(tag, "svg") == 0 || strcmp(tag, "template") == 0 ||
                         strcmp(tag, "iframe") == 0 || strcmp(tag, "object") == 0)) {
            if (!self_close) {
                const char *se = find_raw_close(p, end, tag);
                p = se;
                while (p < end && *p != '>') {
                    p++;
                }

                if (p < end) {
                    p++;
                }
            }

            continue;
        }

        if (strcmp(tag, "title") == 0) {
            in_title = !closing;
            continue;
        }

        if (strcmp(tag, "head") == 0) {
            continue;
        }

        if (!closing && strcmp(tag, "base") == 0) {
            char href[BNET_MAX_URL];

            if (get_attr(attr_s, attr_e, "href", href, sizeof href) && href[0]) {
                char resolved[BNET_MAX_URL];
                bnet_resolve_rel_url(lc->base_url, href, resolved, sizeof resolved);

                if (resolved[0]) {
                    scpy(lc->base_url, resolved, sizeof lc->base_url);
                }
            }

            continue;
        }

        /* Common attributes: id, class, style, hidden */
        char attr_id[128] = "", attr_cls[256] = "", attr_sty[512] = "", attr_hid[16] = "";
        CssProps cp;
        memset(&cp, 0, sizeof cp);

        if (!closing) {
            get_attr(attr_s, attr_e, "id", attr_id, sizeof attr_id);
            get_attr(attr_s, attr_e, "class", attr_cls, sizeof attr_cls);
            get_attr(attr_s, attr_e, "style", attr_sty, sizeof attr_sty);
            int html_hid = get_attr(attr_s, attr_e, "hidden", attr_hid, sizeof attr_hid);
            css_match(&lc->sheet, tag, attr_cls, attr_id, attr_sty, &cp);

            if (strcmp(tag, "body") == 0 && cp.has_bg) {
                lc->doc->page_bg = cp.bg;
                lc->doc->has_page_bg = 1;
                cp.has_bg = 0; /* don't paint bg pill on every text run */
            }

            if (attr_id[0] && lc->hidden_depth == 0) {
                add_anchor(lc->doc, attr_id, lc->y);
            }

            if (!self_close) {
                lc_push_frame(lc, tag, &cp, html_hid);
            } else if (html_hid || cp.display_none > 0) {
                continue;
            }
        } else {
            lc_pop_frame(lc, tag);
        }

        if (lc->hidden_depth > 0) {
            continue;
        }

        /* Table delegation */
        if (!closing && strcmp(tag, "table") == 0) {
            const char *te = find_matching_close(p, end, "table");
            layout_table(lc, p, te);
            p = te;
            while (p < end && *p != '>') {
                p++;
            }

            if (p < end) {
                p++;
            }

            lc_pop_frame(lc, "table");
            continue;
        }

        /* Headings */
        if (tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6' && tag[2] == 0) {
            int lvl = tag[1] - '0';

            if (!closing) {
                lc_newline(lc, lvl == 1 ? 12 : 10);
                lc->heading = lvl;
            } else {
                lc_newline(lc, 0);

                if (lc->heading == 1) {
                    add_run_ex(lc->doc, lc->left_x, lc->y + 2, lc->right_x - lc->left_x, 1, ST_HR,
                               0, 0, 0, -1, -1, -1, -1, NULL, 0);
                    lc->y += 6;
                }

                lc->heading = 0;
                lc_newline(lc, 6);
            }
        } else if (strcmp(tag, "p") == 0 || strcmp(tag, "figure") == 0 ||
                   strcmp(tag, "figcaption") == 0) {
            lc_newline(lc, closing ? 8 : 8);
        } else if (strcmp(tag, "div") == 0 || strcmp(tag, "section") == 0 ||
                   strcmp(tag, "article") == 0 || strcmp(tag, "header") == 0 ||
                   strcmp(tag, "footer") == 0 || strcmp(tag, "main") == 0 ||
                   strcmp(tag, "aside") == 0 || strcmp(tag, "details") == 0 ||
                   strcmp(tag, "summary") == 0 || strcmp(tag, "dl") == 0 ||
                   strcmp(tag, "dt") == 0 || strcmp(tag, "dd") == 0) {
            if (strcmp(tag, "dt") == 0) {
                if (!closing) {
                    lc_newline(lc, 6);
                    lc->bold++;
                } else {
                    lc->bold--;
                    lc_newline(lc, 0);
                }
            } else if (strcmp(tag, "dd") == 0) {
                if (!closing) {
                    lc_newline(lc, 0);
                    lc->left_x += 20;
                    lc->x = lc->left_x;
                } else {
                    lc_newline(lc, 4);
                    lc->left_x -= 20;

                    if (lc->left_x < BDOC_PAGE_PAD_X) {
                        lc->left_x = BDOC_PAGE_PAD_X;
                    }

                    lc->x = lc->left_x;
                }
            } else {
                lc_newline(lc, 0);
            }
        } else if (strcmp(tag, "nav") == 0) {
            lc_newline(lc, closing ? 6 : 4);

            if (!closing) {
                lc->nav_depth++;
                lc->nav_links = 0;
            } else if (lc->nav_depth > 0) {
                lc->nav_depth--;
            }
        } else if (strcmp(tag, "br") == 0) {
            if (lc->at_line_start) {
                lc->y += bdoc_line_h_for_style(lc->fonts, lc_style(lc));
            } else {
                lc_newline(lc, 0);
            }
        } else if (strcmp(tag, "hr") == 0) {
            lc_newline(lc, 8);
            add_run_ex(lc->doc, lc->left_x, lc->y, lc->right_x - lc->left_x, 2, ST_HR, 0, 0, 0, -1,
                       -1, -1, -1, NULL, 0);
            lc->y += 10;
            lc->block_margin = 8;
        } else if (strcmp(tag, "ul") == 0 || strcmp(tag, "ol") == 0) {
            if (!closing) {
                lc_newline(lc, lc->list_depth == 0 ? 6 : 0);

                if (lc->list_depth < 8) {
                    lc->list_ol[lc->list_depth] = (tag[0] == 'o');
                    lc->list_num[lc->list_depth] = 0;
                    lc->list_depth++;
                    lc->left_x += 22;
                    lc->x = lc->left_x;
                }
            } else if (lc->list_depth > 0) {
                lc_newline(lc, 0);
                lc->list_depth--;
                lc->left_x -= 22;

                if (lc->left_x < BDOC_PAGE_PAD_X) {
                    lc->left_x = BDOC_PAGE_PAD_X;
                }

                lc->x = lc->left_x;

                if (lc->list_depth == 0) {
                    lc_newline(lc, 6);
                }
            }
        } else if (strcmp(tag, "li") == 0) {
            if (!closing) {
                /* Compact horizontal nav lists inside <nav> (GUI only) */
                if (!lc->dump_mode && lc->nav_depth > 0 && lc->list_depth == 1 &&
                    !lc->at_line_start && lc->x < lc->right_x - 100) {
                    lc_emit_word(lc, "|", 1, ST_SMALL);
                    lc->need_space = 1;
                } else {
                    lc_newline(lc, 0);
                    char mark_s[16];

                    if (lc->list_depth > 0 && lc->list_ol[lc->list_depth - 1]) {
                        lc->list_num[lc->list_depth - 1]++;
                        snprintf(mark_s, sizeof mark_s, "%d.", lc->list_num[lc->list_depth - 1]);
                    } else {
                        scpy(mark_s, "*", sizeof mark_s);
                    }

                    int mw =
                        bdoc_measure_text(lc->dc, lc->fonts->bold, mark_s, (int)strlen(mark_s));
                    int lh = bdoc_line_h_for_style(lc->fonts, ST_BODY);

                    int mx = lc->left_x - mw - 6;
                    if (mx < BDOC_PAGE_PAD_X) {
                        mx = BDOC_PAGE_PAD_X;
                    }

                    add_run_ex(lc->doc, mx, lc->y, mw, lh, ST_BOLD, 0, 0, 0, -1, -1, -1, -1, mark_s,
                               (int)strlen(mark_s));
                    lc->line_h = lh;
                    lc->at_line_start = 0;
                    lc->need_space = 0;
                }
            } else {
                if (!(!lc->dump_mode && lc->nav_depth > 0 && lc->list_depth == 1)) {
                    lc_newline(lc, 0);
                }
            }
        } else if (strcmp(tag, "blockquote") == 0) {
            if (!closing) {
                lc_newline(lc, 6);
                lc->quote_depth++;
                lc->left_x += 18;
                lc->x = lc->left_x;
            } else if (lc->quote_depth > 0) {
                lc_newline(lc, 0);
                lc->quote_depth--;
                lc->left_x -= 18;

                if (lc->left_x < BDOC_PAGE_PAD_X) {
                    lc->left_x = BDOC_PAGE_PAD_X;
                }

                lc->x = lc->left_x;
                lc_newline(lc, 6);
            }
        } else if (strcmp(tag, "pre") == 0) {
            if (!closing) {
                lc_newline(lc, 6);
                lc->pre++;

                if (!lc->dump_mode && lc->pre == 1) {
                    lc->pre_bg_run = lc->doc->nruns;
                    lc->pre_start_y = lc->y;
                    add_run_ex(lc->doc, lc->left_x - 6, lc->y - 4, (lc->right_x - lc->left_x) + 12,
                               20, ST_PRE_BG, 0, 0, 0, -1, -1, -1, -1, NULL, 0);
                    lc->left_x += 6;
                    lc->x = lc->left_x;
                }

                if (p < end && *p == '\r') {
                    p++;
                }

                if (p < end && *p == '\n') {
                    p++;
                }
            } else if (lc->pre > 0) {
                lc_newline(lc, 0);

                if (!lc->dump_mode && lc->pre == 1) {
                    if (lc->pre_bg_run >= 0 && lc->pre_bg_run < lc->doc->nruns) {
                        lc->doc->runs[lc->pre_bg_run].h = (lc->y - lc->pre_start_y) + 8;
                    }

                    lc->pre_bg_run = -1;
                    lc->left_x -= 6;

                    if (lc->left_x < BDOC_PAGE_PAD_X) {
                        lc->left_x = BDOC_PAGE_PAD_X;
                    }

                    lc->x = lc->left_x;
                }

                lc->pre--;
                lc_newline(lc, 6);
            }
        } else if (strcmp(tag, "code") == 0 || strcmp(tag, "tt") == 0 || strcmp(tag, "kbd") == 0 ||
                   strcmp(tag, "samp") == 0) {
            if (!closing) {
                lc->code++;
            } else if (lc->code > 0) {
                lc->code--;
            }
        } else if (strcmp(tag, "b") == 0 || strcmp(tag, "strong") == 0) {
            if (!closing) {
                lc->bold++;
            } else if (lc->bold > 0) {
                lc->bold--;
            }
        } else if (strcmp(tag, "i") == 0 || strcmp(tag, "em") == 0 || strcmp(tag, "cite") == 0) {
            if (!closing) {
                lc->italic++;
            } else if (lc->italic > 0) {
                lc->italic--;
            }
        } else if (strcmp(tag, "u") == 0 || strcmp(tag, "ins") == 0) {
            if (!closing) {
                lc->underl++;
            } else if (lc->underl > 0) {
                lc->underl--;
            }
        } else if (strcmp(tag, "s") == 0 || strcmp(tag, "del") == 0 || strcmp(tag, "strike") == 0) {
            if (!closing) {
                lc->strike++;
            } else if (lc->strike > 0) {
                lc->strike--;
            }
        } else if (strcmp(tag, "mark") == 0) {
            if (!closing) {
                lc->mark++;
            } else if (lc->mark > 0) {
                lc->mark--;
            }
        } else if (strcmp(tag, "small") == 0 || strcmp(tag, "sub") == 0 ||
                   strcmp(tag, "sup") == 0) {
            if (!closing) {
                lc->small_c++;
            } else if (lc->small_c > 0) {
                lc->small_c--;
            }
        } else if (strcmp(tag, "a") == 0) {
            if (!closing) {
                char aname[128];

                if (get_attr(attr_s, attr_e, "name", aname, sizeof aname) && aname[0]) {
                    add_anchor(lc->doc, aname, lc->y);
                }

                char href[BNET_MAX_URL];

                if (get_attr(attr_s, attr_e, "href", href, sizeof href) && href[0]) {
                    /* Preserve exact --dump link count: ignore #fragment-only links in dump_mode */
                    if (lc->dump_mode && href[0] == '#') {
                        lc->link_idx = -1;
                    } else {
                        char resolved[BNET_MAX_URL];
                        bnet_resolve_rel_url(lc->base_url, href, resolved, sizeof resolved);

                        if (lc->dump_mode) {
                            char *hash = strchr(resolved, '#');
                            if (hash) {
                                *hash = 0;
                            }
                        }

                        lc->link_idx = resolved[0] ? add_link(lc->doc, resolved) : -1;
                    }
                }
            } else {
                lc->link_idx = -1;
            }
        } else if (strcmp(tag, "img") == 0 && !closing) {
            char alt[160] = "", src[BNET_MAX_URL] = "", wa[24] = "", ha[24] = "";
            get_attr(attr_s, attr_e, "alt", alt, sizeof alt);
            get_attr(attr_s, attr_e, "src", src, sizeof src);
            get_attr(attr_s, attr_e, "width", wa, sizeof wa);
            get_attr(attr_s, attr_e, "height", ha, sizeof ha);
            int aw = atoi(wa), ah = atoi(ha);

            if (lc->dump_mode) {
                if (alt[0]) {
                    char buf[200];
                    snprintf(buf, sizeof buf, "[img: %s]", alt);
                    lc_emit_word(lc, buf, (int)strlen(buf), ST_ITALIC);
                }
            } else if (src[0]) {
                char resolved[BNET_MAX_URL];
                bnet_resolve_rel_url(lc->base_url, src, resolved, sizeof resolved);

                int idx = resolved[0] ? find_or_add_img(lc->doc, resolved, alt, aw, ah) : -1;
                if (idx >= 0) {
                    const DocImage *im = &lc->doc->imgs[idx];

                    int max_w = lc->right_x - lc->left_x;
                    if (max_w < 64) {
                        max_w = 64;
                    }

                    int dw = 0, dh = 0;

                    if (im->state == IMG_READY && im->w > 0 && im->h > 0) {
                        dw = (aw > 0 && aw <= max_w) ? aw : im->w;
                        dh = (ah > 0 && ah <= 1200) ? ah : (aw > 0 ? (im->h * dw) / im->w : im->h);

                        if (dw > max_w) {
                            dh = (dh * max_w) / dw;
                            dw = max_w;
                        }

                        if (dw < 8) {
                            dw = 8;
                        }

                        if (dh < 8) {
                            dh = 8;
                        }
                    } else if (im->state == IMG_PENDING) {
                        dw = (aw > 0 && aw <= max_w) ? aw : (alt[0] ? 140 : 32);
                        dh = (ah > 0 && ah <= 400) ? ah : 24;
                    } else if (alt[0]) {
                        char buf[200];
                        snprintf(buf, sizeof buf, "[img: %s]", alt);
                        lc_emit_word(lc, buf, (int)strlen(buf), ST_ITALIC);
                        continue;
                    }

                    if (dw > 0 && dh > 0) {
                        if (!lc->at_line_start && lc->x + dw > lc->right_x) {
                            lc_newline(lc, 0);
                        }

                        if (dw >= max_w / 2 && !lc->at_line_start) {
                            lc_newline(lc, 4);
                        }

                        add_run_ex(lc->doc, lc->x, lc->y, dw, dh, ST_IMAGE, 0, 0, 0, lc->link_idx,
                                   -1, -1, idx, alt[0] ? alt : NULL, (int)strlen(alt));
                        lc->x += dw + 6;

                        if (dh + 4 > lc->line_h) {
                            lc->line_h = dh + 4;
                        }

                        lc->at_line_start = 0;
                        lc->need_space = 0;
                    }
                }
            } else if (alt[0]) {
                char buf[200];
                snprintf(buf, sizeof buf, "[img: %s]", alt);
                lc_emit_word(lc, buf, (int)strlen(buf), ST_ITALIC);
            }
        } else if (strcmp(tag, "form") == 0) {
            if (!closing) {
                char act[BNET_MAX_URL] = "", meth[16] = "";
                get_attr(attr_s, attr_e, "action", act, sizeof act);
                get_attr(attr_s, attr_e, "method", meth, sizeof meth);
                char resolved[BNET_MAX_URL];

                if (act[0]) {
                    bnet_resolve_rel_url(lc->base_url, act, resolved, sizeof resolved);
                } else {
                    scpy(resolved, lc->base_url, sizeof resolved);
                }

                lc->cur_form = add_form(lc->doc, resolved, bnet_str_ieq(meth, "post"));
                lc_newline(lc, 6);
            } else {
                lc->cur_form = -1;
                lc_newline(lc, 6);
            }
        } else if (strcmp(tag, "input") == 0 && !closing) {
            char itype[32] = "text", iname[128] = "", ival[512] = "", iph[128] = "", ichk[16] = "";
            get_attr(attr_s, attr_e, "type", itype, sizeof itype);
            get_attr(attr_s, attr_e, "name", iname, sizeof iname);
            get_attr(attr_s, attr_e, "value", ival, sizeof ival);
            get_attr(attr_s, attr_e, "placeholder", iph, sizeof iph);
            int chk = get_attr(attr_s, attr_e, "checked", ichk, sizeof ichk);
            int fi = lc->cur_form >= 0 ? lc->cur_form : add_form(lc->doc, lc->base_url, 0);

            if (bnet_str_ieq(itype, "hidden")) {
                add_ctrl(lc->doc, fi, FC_HIDDEN, iname, ival, "", 0);
            } else if (bnet_str_ieq(itype, "text") || bnet_str_ieq(itype, "search") ||
                       bnet_str_ieq(itype, "email") || bnet_str_ieq(itype, "url") ||
                       bnet_str_ieq(itype, "password") || itype[0] == 0) {
                int kind = bnet_str_ieq(itype, "password") ? FC_PASSWORD : FC_TEXT;
                int ci = add_ctrl(lc->doc, fi, kind, iname[0] ? iname : "q", ival, iph, 0);
                int bw = 280, bh = lc->fonts->body_h + 10;

                if (lc->right_x - lc->left_x < 340) {
                    bw = lc->right_x - lc->left_x - 80;
                }

                if (bw < 120) {
                    bw = 120;
                }

                if (!lc->at_line_start && lc->x + bw > lc->right_x) {
                    lc_newline(lc, 4);
                }

                add_run_ex(lc->doc, lc->x, lc->y, bw, bh, ST_INPUT, 0, 0, 0, -1, fi, ci, -1, NULL,
                           0);
                lc->x += bw + 8;

                if (bh > lc->line_h) {
                    lc->line_h = bh;
                }

                lc->at_line_start = 0;
                lc->need_space = 0;
            } else if (bnet_str_ieq(itype, "checkbox")) {
                int ci = add_ctrl(lc->doc, fi, FC_CHECKBOX, iname, ival[0] ? ival : "on", "", chk);
                int bh = lc->fonts->body_h + 4;

                if (!lc->at_line_start && lc->x + 22 > lc->right_x) {
                    lc_newline(lc, 4);
                }

                add_run_ex(lc->doc, lc->x, lc->y + 2, 16, 16, ST_CHECKBOX, 0, 0, 0, -1, fi, ci, -1,
                           NULL, 0);
                lc->x += 22;

                if (bh > lc->line_h) {
                    lc->line_h = bh;
                }

                lc->at_line_start = 0;
                lc->need_space = 0;
            } else if (bnet_str_ieq(itype, "submit") || bnet_str_ieq(itype, "button")) {
                const char *lbl = ival[0] ? ival : "Submit";
                int ci = add_ctrl(lc->doc, fi, FC_SUBMIT, iname, lbl, "", 0);
                int bw = bdoc_measure_text(lc->dc, lc->fonts->bold, lbl, (int)strlen(lbl)) + 22;
                int bh = lc->fonts->body_h + 10;

                if (!lc->at_line_start && lc->x + bw > lc->right_x) {
                    lc_newline(lc, 4);
                }

                add_run_ex(lc->doc, lc->x, lc->y, bw, bh, ST_SUBMIT, 0, 0, 0, -1, fi, ci, -1, lbl,
                           (int)strlen(lbl));
                lc->x += bw + 8;

                if (bh > lc->line_h) {
                    lc->line_h = bh;
                }

                lc->at_line_start = 0;
                lc->need_space = 0;
            }
        } else if (strcmp(tag, "button") == 0 && !closing) {
            /* Render simple <button>Text</button> inside forms as a submit button */
            const char *be = find_matching_close(p, end, "button");
            char lbl[64] = "";
            int ll = 0, in_t = 0;
            for (const char *q = p; q < be && ll < 48; q++) {
                if (*q == '<') {
                    in_t = 1;
                } else if (*q == '>') {
                    in_t = 0;
                } else if (!in_t && (unsigned char)*q >= ' ') {
                    if (!(*q == ' ' && (ll == 0 || lbl[ll - 1] == ' '))) {
                        lbl[ll++] = *q;
                    }
                }
            }
            while (ll > 0 && lbl[ll - 1] == ' ') {
                ll--;
            }
            lbl[ll] = 0;

            if (!lbl[0]) {
                scpy(lbl, "Submit", sizeof lbl);
            }

            if (lc->cur_form >= 0) {
                char bname[128] = "", bval[128] = "";
                get_attr(attr_s, attr_e, "name", bname, sizeof bname);
                get_attr(attr_s, attr_e, "value", bval, sizeof bval);
                int ci =
                    add_ctrl(lc->doc, lc->cur_form, FC_SUBMIT, bname, bval[0] ? bval : lbl, "", 0);
                int bw = bdoc_measure_text(lc->dc, lc->fonts->bold, lbl, (int)strlen(lbl)) + 22;
                int bh = lc->fonts->body_h + 10;

                if (!lc->at_line_start && lc->x + bw > lc->right_x) {
                    lc_newline(lc, 4);
                }

                add_run_ex(lc->doc, lc->x, lc->y, bw, bh, ST_SUBMIT, 0, 0, 0, -1, lc->cur_form, ci,
                           -1, lbl, (int)strlen(lbl));
                lc->x += bw + 8;

                if (bh > lc->line_h) {
                    lc->line_h = bh;
                }

                lc->at_line_start = 0;
            } else {
                lc_emit_word(lc, lbl, (int)strlen(lbl), ST_BOLD);
            }

            p = be;
            while (p < end && *p != '>') {
                p++;
            }

            if (p < end) {
                p++;
            }

            lc_pop_frame(lc, "button");
        }
    }
}

void bdoc_layout_html(DocState *doc, HDC dc, const DocFonts *fonts, const char *base_url,
                      const char *html, size_t len, int view_w, int dump_mode)
{
    LayoutCtx *lc = (LayoutCtx *)calloc(1, sizeof *lc);
    if (!lc) {
        return;
    }

    lc->doc = doc;
    lc->dc = dc;
    lc->fonts = fonts;
    lc->dump_mode = dump_mode;
    scpy(lc->base_url, base_url ? base_url : "", sizeof lc->base_url);

    /* Keep prose comfortable on very wide viewports (> 1060px), while keeping
       left_x == BDOC_PAGE_PAD_X at default 920px width (matching test.py click coords). */
    int pad_x = BDOC_PAGE_PAD_X;

    int usable = view_w - BDOC_SCROLL_W - 2 * BDOC_PAGE_PAD_X;
    if (!dump_mode && usable > 980) {
        pad_x = (view_w - BDOC_SCROLL_W - 980) / 2;
        if (pad_x < BDOC_PAGE_PAD_X) {
            pad_x = BDOC_PAGE_PAD_X;
        }
    }

    lc->left_x = pad_x;

    lc->right_x = view_w - BDOC_SCROLL_W - pad_x;
    if (lc->right_x < lc->left_x + 120) {
        lc->right_x = lc->left_x + 120;
    }

    lc->x = lc->left_x;
    lc->y = BDOC_PAGE_PAD_Y;
    lc->at_line_start = 1;
    lc->link_idx = -1;
    lc->cur_form = -1;
    lc->pre_bg_run = -1;

    doc->page_title[0] = 0;
    layout_html_range(lc, html, html + len);
    lc_newline(lc, 0);
    doc->doc_h = lc->y + BDOC_PAGE_PAD_Y;
    free(lc);
}

void bdoc_layout_plain_text(DocState *doc, HDC dc, const DocFonts *fonts, const char *hdrs,
                            size_t hlen, const char *body, size_t blen, int view_w,
                            int show_headers)
{
    int y = BDOC_PAGE_PAD_Y;
    int max_x = view_w - BDOC_SCROLL_W - BDOC_PAGE_PAD_X;
    int lh = bdoc_line_h_for_style(fonts, ST_PRE);

    if (max_x < BDOC_PAGE_PAD_X + 120) {
        max_x = BDOC_PAGE_PAD_X + 120;
    }

    for (int pass = 0; pass < 2; pass++) {
        const char *s = (pass == 0) ? hdrs : body;
        size_t len = (pass == 0) ? hlen : blen;
        int style = (pass == 0) ? ST_BOLD : ST_PRE;

        if (pass == 0 && (!show_headers || !s || !len)) {
            continue;
        }

        if (pass == 1 && show_headers && hdrs && hlen) {
            add_run_ex(doc, BDOC_PAGE_PAD_X, y + 4, max_x - BDOC_PAGE_PAD_X, 2, ST_HR, 0, 0, 0, -1,
                       -1, -1, -1, NULL, 0);
            y += 14;
        }

        if (!s || !len) {
            continue;
        }

        const char *p = s, *end = s + len;
        int lines = 0;
        while (p < end && lines < 8000) {
            const char *ls = p;
            while (p < end && *p != '\n') {
                p++;
            }

            const char *le = p;
            if (le > ls && le[-1] == '\r') {
                le--;
            }

            if (p < end && *p == '\n') {
                p++;
            }

            char buf[512];
            int bl = 0;
            for (const char *q = ls; q < le && bl < (int)sizeof buf - 4; q++) {
                if (*q == '\t') {
                    int sp = 4 - (bl & 3);
                    while (sp-- && bl < (int)sizeof buf - 1) {
                        buf[bl++] = ' ';
                    }
                } else if ((unsigned char)*q >= 32) {
                    buf[bl++] = *q;
                }
            }

            if (bl > 0) {
                int w = bdoc_measure_text(dc, bdoc_font_for_style(fonts, style), buf, bl);
                add_run_ex(doc, BDOC_PAGE_PAD_X, y, w, lh, style, 0, 0, 0, -1, -1, -1, -1, buf, bl);
            }

            y += lh;
            lines++;
        }
    }
    doc->doc_h = y + BDOC_PAGE_PAD_Y;
}

int bdoc_build_form_submit(const DocState *doc, int form_idx, const char *cur_url, char *url_out,
                           size_t url_cap, char *post_out, size_t post_cap, int *is_post_out)
{
    if (form_idx < 0 || form_idx >= doc->nforms) {
        return 0;
    }

    const FormGroup *fg = &doc->forms[form_idx];
    char payload[4096];
    size_t po = 0;
    payload[0] = 0;
    for (int i = 0; i < doc->nctrls; i++) {
        const FormCtrl *c = &doc->ctrls[i];
        if (c->form_idx != form_idx) {
            continue;
        }

        if (c->kind == FC_SUBMIT) {
            continue;
        }

        if (c->kind == FC_CHECKBOX && !c->checked) {
            continue;
        }

        if (!c->name[0]) {
            continue;
        }

        char en[256], ev[1024];
        bnet_url_encode(c->name, en, sizeof en);
        bnet_url_encode(c->value, ev, sizeof ev);

        int n = snprintf(payload + po, sizeof payload - po, "%s%s=%s", po ? "&" : "", en, ev);
        if (n <= 0 || po + (size_t)n >= sizeof payload) {
            break;
        }

        po += (size_t)n;
    }

    char base_act[BNET_MAX_URL];
    bnet_split_fragment(fg->action[0] ? fg->action : cur_url, base_act, sizeof base_act, NULL, 0);

    if (fg->is_post) {
        scpy(url_out, base_act, (int)url_cap);
        scpy(post_out, payload, (int)post_cap);

        if (is_post_out) {
            *is_post_out = 1;
        }
    } else {
        /* For GET form submission, replace existing query string */
        char *q = strchr(base_act, '?');
        if (q) {
            *q = 0;
        }

        if (payload[0]) {
            snprintf(url_out, url_cap, "%s?%s", base_act, payload);
        } else {
            scpy(url_out, base_act, (int)url_cap);
        }

        if (post_out && post_cap) {
            post_out[0] = 0;
        }

        if (is_post_out) {
            *is_post_out = 0;
        }
    }

    return 1;
}

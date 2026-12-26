/* browser_dump.c -- browser --dump: prints a page without a window.
 */
#include "browser_int.h"

int           g_dump_js = 0;

/* ------------------------------------------------------------------ headless --dump mode */

static void out_bytes(const char *s, size_t n)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD w;
    while (n) {
        DWORD chunk = n > 32768 ? 32768 : (DWORD)n;
        if (!WriteFile(h, s, chunk, &w, NULL) || !w) break;
        s += w; n -= w;
    }
}

static void out_fmt(const char *fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) out_bytes(buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
}

int dump_page(const char *raw_url, const char *ca_path, unsigned tls_flags)
{
    char url[BNET_MAX_URL];
    while (*raw_url == ' ' || *raw_url == '\t') raw_url++;
    scpy(url, raw_url, sizeof url);
    size_t n = strlen(url);
    while (n > 0 && (url[n - 1] == ' ' || url[n - 1] == '\t' || url[n - 1] == '\r' || url[n - 1] == '\n'))
        url[--n] = 0;
    if (!url[0]) {
        out_fmt("usage: browser [address] | browser --dump [--ca <file>] [--insecure] <address>\n");
        return 2;
    }

    FetchResult *r = NULL;
    int status = 200, is_html = 1;
    size_t body_len = 0;
    const char *body = bdoc_home_html(&body_len);

    if (!bnet_str_ieq(url, "about:home")) {
        if (!bnet_str_iprefix(url, "http://") && !bnet_str_iprefix(url, "https://")) {
            char t[BNET_MAX_URL];
            snprintf(t, sizeof t, "http://%s", url);
            scpy(url, t, sizeof url);
        }
        FetchOpts fo;
        memset(&fo, 0, sizeof fo);
        fo.ca_path = ca_path && ca_path[0] ? ca_path : NULL;
        fo.tls_flags = tls_flags;
        r = bnet_fetch(url, &fo);
        if (!r || !r->ok) {
            out_fmt("browser: error: %s\n", r && r->error[0] ? r->error : "the page could not be fetched");
            bnet_free_result(r);
            return 1;
        }
        scpy(url, r->final_url, sizeof url);
        status = r->http_status;
        is_html = bnet_result_is_html(r);
        body = r->body;
        body_len = r->body_len;
    }

    DocFonts df;
    memset(&df, 0, sizeof df);
    df.mono = CreateFontA(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, FIXED_PITCH, "Consolas");
    df.body = df.bold = df.h1 = df.h2 = df.small_f = df.mono;
    HDC dc = CreateCompatibleDC(NULL);
    bdoc_widths_reset();
    int cw = bdoc_measure_text(dc, df.mono, "M", 1);
    if (cw < 4) cw = 8;
    int mh = 17;
    if (dc) {
        TEXTMETRICA tm;
        HGDIOBJ old = SelectObject(dc, df.mono);
        if (GetTextMetricsA(dc, &tm) && tm.tmHeight > 0) mh = tm.tmHeight;
        SelectObject(dc, old);
    }
    df.body_h = df.h1_h = df.h2_h = df.mono_h = df.small_h = mh;
    int view_w = BDOC_DUMP_COLS * cw + 2 * BDOC_PAGE_PAD_X + BDOC_SCROLL_W;

    char *js_html = NULL;
    char js_title[256] = "";
    if (is_html && g_dump_js && bjs_available()) {
        BjsLoadOpts jo;
        memset(&jo, 0, sizeof jo);
        jo.ca_path = ca_path && ca_path[0] ? ca_path : NULL;
        jo.tls_flags = tls_flags;
        jo.fetch_external = 1;
        BrowserJs *js = bjs_create_and_run(url, body, body_len, &jo);
        if (js) {
            size_t jlen = 0;
            js_html = bjs_serialize_html(js, &jlen);
            if (js_html) { body = js_html; body_len = jlen; }
            scpy(js_title, bjs_title(js), sizeof js_title);
            bjs_destroy(js);
        }
    }

    DocState doc;
    memset(&doc, 0, sizeof doc);
    if (is_html) bdoc_layout_html(&doc, dc, &df, url, body, body_len, view_w, 1);
    else bdoc_layout_plain_text(&doc, dc, &df, NULL, 0, body, body_len, view_w, 0);
    if (dc) DeleteDC(dc);

    const char *final_title = js_title[0] ? js_title : (is_html ? doc.page_title : "");
    out_fmt("url: %s\nstatus: %d\ntitle: %s\n", url, status, final_title);

    char *txt = NULL;
    size_t len = 0, cap = 0;
    int lines = 0, col = 0, line_y = 0, line_bottom = 0, line_end_x = 0, have_line = 0;
    for (int i = 0; i < doc.nruns; i++) {
        const Run *q = &doc.runs[i];
        const char *t = bdoc_run_text(&doc, q);
        int tl = q->len;
        char box[64];
        if (q->style == ST_QUOTE_BAR || q->style == ST_PRE_BG || q->style == ST_BOX_BG || q->style == ST_BOX_BORDER)
            continue;
        if (q->style == ST_HR) {
            if (q->h < 2) continue;
            t = "----------------"; tl = 16;
        } else if (q->style == ST_INPUT) {
            t = "[____________]"; tl = 14;
        } else if (q->style == ST_CHECKBOX) {
            int chk = (q->ctrl_idx >= 0 && q->ctrl_idx < doc.nctrls) ? doc.ctrls[q->ctrl_idx].checked : 0;
            t = chk ? "[x]" : "[ ]"; tl = 3;
        } else if (q->style == ST_SUBMIT) {
            int sl = q->len < 40 ? q->len : 40;
            tl = snprintf(box, sizeof box, "[%.*s]", sl, t ? t : "");
            t = box;
        }
        if (!t || tl <= 0) continue;
        if (!have_line || q->y != line_y) {
            if (have_line) {
                int gap = q->y - line_bottom;
                bnet_append_buf(&txt, &len, &cap, "\n", 1, 2 * BNET_MAX_BODY);
                for (int k = gap >= 6 ? 1 + (gap - 6) / (mh + 5) : 0; k > 0; k--, lines++)
                    bnet_append_buf(&txt, &len, &cap, "\n", 1, 2 * BNET_MAX_BODY);
            }
            have_line = 1; lines++;
            line_y = q->y; line_bottom = q->y + q->h; col = 0;
        }
        if (q->y + q->h > line_bottom) line_bottom = q->y + q->h;
        int want = (q->x - BDOC_PAGE_PAD_X) / cw;
        if (col > 0) {
            if (q->x <= line_end_x) want = col;
            else if (want <= col) want = col + 1;
        }
        for (; col < want; col++) bnet_append_buf(&txt, &len, &cap, " ", 1, 2 * BNET_MAX_BODY);
        bnet_append_buf(&txt, &len, &cap, t, (size_t)tl, 2 * BNET_MAX_BODY);
        col += tl;
        line_end_x = q->x + q->w;
    }
    if (have_line) bnet_append_buf(&txt, &len, &cap, "\n", 1, 2 * BNET_MAX_BODY);
    if (txt) out_bytes(txt, len);
    free(txt);
    for (int i = 0; i < doc.nlinks; i++) out_fmt("[%d] %s\n", i + 1, doc.links[i].url);
    out_fmt("browser: %d line%s, %d link%s\n", lines, lines == 1 ? "" : "s", doc.nlinks, doc.nlinks == 1 ? "" : "s");

    bdoc_clear(&doc, 0);
    free(doc.runs); free(doc.arena); free(doc.links); free(doc.forms); free(doc.ctrls); free(doc.anchors);
    free(js_html);
    bnet_free_result(r);
    DeleteObject(df.mono);
    return 0;
}

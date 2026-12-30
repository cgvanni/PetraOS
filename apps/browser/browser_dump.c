/* browser_dump.c -- browser --dump: prints a page without a window.
 */
#include "browser_int.h"
#include <winhttp.h>

int g_dump_js = 0;

/* ------------------------------------------------------------------ headless --dump mode */

static void out_bytes(const char *s, size_t n)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD w;
    while (n) {
        DWORD chunk = n > 32768 ? 32768 : (DWORD)n;
        if (!WriteFile(h, s, chunk, &w, NULL) || !w) {
            break;
        }

        s += w;
        n -= w;
    }
}

static void out_fmt(const char *fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (n > 0) {
        out_bytes(buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
    }
}

int dump_page(const char *raw_url, const char *ca_path, unsigned tls_flags)
{
    char url[BNET_MAX_URL];
    while (*raw_url == ' ' || *raw_url == '\t') {
        raw_url++;
    }
    scpy(url, raw_url, sizeof url);
    size_t n = strlen(url);
    while (n > 0 &&
           (url[n - 1] == ' ' || url[n - 1] == '\t' || url[n - 1] == '\r' || url[n - 1] == '\n')) {
        url[--n] = 0;
    }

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
            out_fmt("browser: error: %s\n",
                    r && r->error[0] ? r->error : "the page could not be fetched");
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
    if (cw < 4) {
        cw = 8;
    }

    int mh = 17;

    if (dc) {
        TEXTMETRICA tm;
        HGDIOBJ old = SelectObject(dc, df.mono);

        if (GetTextMetricsA(dc, &tm) && tm.tmHeight > 0) {
            mh = tm.tmHeight;
        }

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
            if (js_html) {
                body = js_html;
                body_len = jlen;
            }

            scpy(js_title, bjs_title(js), sizeof js_title);
            bjs_destroy(js);
        }
    }

    DocState doc;
    memset(&doc, 0, sizeof doc);

    if (is_html) {
        bdoc_layout_html(&doc, dc, &df, url, body, body_len, view_w, 1);
    } else {
        bdoc_layout_plain_text(&doc, dc, &df, NULL, 0, body, body_len, view_w, 0);
    }

    if (dc) {
        DeleteDC(dc);
    }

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

        if (q->style == ST_QUOTE_BAR || q->style == ST_PRE_BG || q->style == ST_BOX_BG ||
            q->style == ST_BOX_BORDER) {
            continue;
        }

        if (q->style == ST_HR) {
            if (q->h < 2) {
                continue;
            }

            t = "----------------";
            tl = 16;
        } else if (q->style == ST_INPUT) {
            t = "[____________]";
            tl = 14;
        } else if (q->style == ST_CHECKBOX) {
            int chk =
                (q->ctrl_idx >= 0 && q->ctrl_idx < doc.nctrls) ? doc.ctrls[q->ctrl_idx].checked : 0;
            t = chk ? "[x]" : "[ ]";
            tl = 3;
        } else if (q->style == ST_SUBMIT) {
            int sl = q->len < 40 ? q->len : 40;
            tl = snprintf(box, sizeof box, "[%.*s]", sl, t ? t : "");
            t = box;
        }

        if (!t || tl <= 0) {
            continue;
        }

        if (!have_line || q->y != line_y) {
            if (have_line) {
                int gap = q->y - line_bottom;
                bnet_append_buf(&txt, &len, &cap, "\n", 1, 2 * BNET_MAX_BODY);
                for (int k = gap >= 6 ? 1 + (gap - 6) / (mh + 5) : 0; k > 0; k--, lines++) {
                    bnet_append_buf(&txt, &len, &cap, "\n", 1, 2 * BNET_MAX_BODY);
                }
            }

            have_line = 1;
            lines++;
            line_y = q->y;
            line_bottom = q->y + q->h;
            col = 0;
        }

        if (q->y + q->h > line_bottom) {
            line_bottom = q->y + q->h;
        }

        int want = (q->x - BDOC_PAGE_PAD_X) / cw;

        if (col > 0) {
            if (q->x <= line_end_x) {
                want = col;
            } else if (want <= col) {
                want = col + 1;
            }
        }

        for (; col < want; col++) {
            bnet_append_buf(&txt, &len, &cap, " ", 1, 2 * BNET_MAX_BODY);
        }
        bnet_append_buf(&txt, &len, &cap, t, (size_t)tl, 2 * BNET_MAX_BODY);
        col += tl;
        line_end_x = q->x + q->w;
    }

    if (have_line) {
        bnet_append_buf(&txt, &len, &cap, "\n", 1, 2 * BNET_MAX_BODY);
    }

    if (txt) {
        out_bytes(txt, len);
    }

    free(txt);
    for (int i = 0; i < doc.nlinks; i++) {
        out_fmt("[%d] %s\n", i + 1, doc.links[i].url);
    }
    out_fmt("browser: %d line%s, %d link%s\n", lines, lines == 1 ? "" : "s", doc.nlinks,
            doc.nlinks == 1 ? "" : "s");

    bdoc_clear(&doc, 0);
    free(doc.runs);
    free(doc.arena);
    free(doc.links);
    free(doc.forms);
    free(doc.ctrls);
    free(doc.anchors);
    free(js_html);
    bnet_free_result(r);
    DeleteObject(df.mono);
    return 0;
}

/* ------------------------------------------------------------------ certificate bypass tests */

static int ct_fail(const char *name, const char *why)
{
    out_fmt("FAIL %s: %s\n", name, why);
    return 1;
}

/* Exercises navigate_tab, handle_fetch_done, tab_sync_from_js, bjs_create_and_run,
 * and bnet_fetch against live local HTTP/HTTPS test endpoints passed on argv:
 *   argv[0] = https_a        (untrusted self-signed HTTPS site A)
 *   argv[1] = https_b        (untrusted self-signed HTTPS site B, different port)
 *   argv[2] = http_redir     (HTTP 302 Location: about:allow-untrusted)
 *   argv[3] = http_meta      (HTML <meta http-equiv="refresh"
 * content="0;url=about:allow-untrusted">) argv[4] = http_js        (HTML
 * <script>location.href='about:allow-untrusted'</script>) argv[5] = https_a_redir_b (site A
 * endpoint that 302-redirects to site B)
 */
int run_cert_selftest(int argc, const char **argv)
{
    if (argc < 6) {
        out_fmt("usage: browser --test-cert <https_a> <https_b> <http_redir> <http_meta> <http_js> "
                "<https_a_redir_b>\n");
        return 2;
    }

    const char *https_a = argv[0];
    const char *https_b = argv[1];
    const char *http_302 = argv[2];
    const char *http_meta = argv[3];
    const char *http_js = argv[4];
    const char *https_ab = argv[5];

    int failed = 0;
    char out_u[BNET_MAX_URL], out_o[300];

    BrowserTab *t = (BrowserTab *)calloc(1, sizeof *t);
    if (!t) {
        return ct_fail("alloc", "out of memory");
    }

    t->id = 1;
    t->hist_pos = -1;
    t->focus_ctrl = -1;
    t->hover_link = -1;

    /* 1. Page link & form submission on a normal web page must NOT allow about:allow-untrusted. */
    scpy(t->cur_url, "http://127.0.0.1/evil", sizeof t->cur_url);
    scpy(t->retry_url, https_a, sizeof t->retry_url);
    t->cert_warn_active = 0;
    navigate_tab(t, "about:allow-untrusted", NAV_PAGE_CLICK, 1, 0, NULL, 0, NULL);

    if (t->loading || t->insecure_origin[0]) {
        failed += ct_fail("page-link", "normal page link enabled untrusted bypass");
    } else {
        out_fmt("PASS page-link: normal page link to about:allow-untrusted blocked\n");
    }

    navigate_tab(t, "about:allow-untrusted", NAV_FORM, 1, 0, NULL, 0, NULL);

    if (t->loading || t->insecure_origin[0]) {
        failed += ct_fail("page-form", "form submission enabled untrusted bypass");
    } else {
        out_fmt("PASS page-form: form submission to about:allow-untrusted blocked\n");
    }

    /* 2. Typed address must NOT allow about:allow-untrusted (even if a cert warning is showing). */
    FetchOpts fo;
    memset(&fo, 0, sizeof fo);
    fo.ca_path = g_ca_path[0] ? g_ca_path : NULL;

    FetchResult *ra = bnet_fetch(https_a, &fo);
    if (!ra || ra->ok || !ra->tls_cert_err) {
        failed += ct_fail("setup-cert-warn", "expected TLS cert error from untrusted site A");
        bnet_free_result(ra);
    } else {
        FetchDoneMsg *dm = (FetchDoneMsg *)calloc(1, sizeof *dm);
        dm->res = ra;
        handle_fetch_done(t, dm); /* renders our own certificate warning page */

        if (!t->cert_warn_active || !t->cert_warn_origin[0]) {
            failed +=
                ct_fail("setup-cert-warn", "handle_fetch_done did not arm cert warning state");
        } else {
            /* Typed address bar while warning page is active -> MUST be rejected */
            navigate_tab(t, "about:allow-untrusted", NAV_TYPED, 1, 0, NULL, 0, NULL);

            if (t->loading || t->insecure_origin[0]) {
                failed += ct_fail("typed-address", "typed about:allow-untrusted was accepted");
            } else {
                out_fmt("PASS typed-address: typed about:allow-untrusted blocked even on warning "
                        "page\n");
            }

            /* Script navigation while warning page is active -> MUST be rejected */
            navigate_tab(t, "about:allow-untrusted", NAV_SCRIPT, 1, 0, NULL, 0, NULL);

            if (t->loading || t->insecure_origin[0]) {
                failed += ct_fail("script-on-warn", "NAV_SCRIPT accepted on warning page");
            } else {
                out_fmt("PASS script-on-warn: NAV_SCRIPT about:allow-untrusted blocked\n");
            }

            /* Form submit while warning page is active -> MUST be rejected */
            navigate_tab(t, "about:allow-untrusted", NAV_FORM, 1, 0, NULL, 0, NULL);

            if (t->loading || t->insecure_origin[0]) {
                failed += ct_fail("form-on-warn", "NAV_FORM accepted on warning page");
            } else {
                out_fmt("PASS form-on-warn: NAV_FORM about:allow-untrusted blocked\n");
            }

            /* Query/fragment variant even via click -> MUST be rejected */
            navigate_tab(t, "about:allow-untrusted#x", NAV_PAGE_CLICK, 1, 0, NULL, 0, NULL);

            if (t->loading || t->insecure_origin[0]) {
                failed += ct_fail("fragment-variant", "about:allow-untrusted#x was accepted");
            } else {
                out_fmt("PASS fragment-variant: about:allow-untrusted#x blocked\n");
            }
        }
    }

    /* 3. Real JavaScript page running location.href = 'about:allow-untrusted' via QuickJS. */
    memset(&fo, 0, sizeof fo);

    FetchResult *rjs = bnet_fetch(http_js, &fo);
    if (!rjs || !rjs->ok) {
        failed += ct_fail("script-live", "failed to fetch http_js test page");
        bnet_free_result(rjs);
    } else if (!bjs_available()) {
        failed += ct_fail("script-live", "QuickJS unavailable in browser build");
        bnet_free_result(rjs);
    } else {
        BjsLoadOpts jo;
        memset(&jo, 0, sizeof jo);
        BrowserJs *js = bjs_create_and_run(http_js, rjs->body, rjs->body_len, &jo);
        char jnav[BNET_MAX_URL] = "";

        if (js) {
            bjs_take_navigation(js, jnav, sizeof jnav);
        }

        bjs_destroy(js);
        bnet_free_result(rjs);

        if (!bnet_str_ieq(jnav, "about:allow-untrusted")) {
            failed += ct_fail("script-live", "script did not request about:allow-untrusted");
        } else {
            navigate_tab(t, jnav, NAV_SCRIPT, 1, 0, NULL, 0, NULL);

            if (t->loading || t->insecure_origin[0]) {
                failed +=
                    ct_fail("script-live", "live QuickJS navigation enabled untrusted bypass");
            } else {
                out_fmt(
                    "PASS script-live: QuickJS location.href='about:allow-untrusted' blocked\n");
            }
        }
    }

    /* 4. Redirects: HTTP 302 and <meta http-equiv="refresh"> to about:allow-untrusted,
     *    plus verifying harmless non-http meta refresh (e.g. "#") does not fail the page. */
    memset(&fo, 0, sizeof fo);

    FetchResult *r302 = bnet_fetch(http_302, &fo);
    if (!r302 || r302->ok || !bnet_str_icontains(r302->error, "Blocked")) {
        failed +=
            ct_fail("redirect-302", "HTTP 302 to about:allow-untrusted was not explicitly blocked");
    } else {
        out_fmt("PASS redirect-302: HTTP 302 to about:allow-untrusted blocked (%s)\n", r302->error);
    }

    bnet_free_result(r302);

    memset(&fo, 0, sizeof fo);

    FetchResult *rmeta = bnet_fetch(http_meta, &fo);
    if (!rmeta || rmeta->ok || !bnet_str_icontains(rmeta->error, "Blocked")) {
        failed += ct_fail("redirect-meta",
                          "meta refresh to about:allow-untrusted was not explicitly blocked");
    } else {
        out_fmt("PASS redirect-meta: meta refresh to about:allow-untrusted blocked (%s)\n",
                rmeta->error);
    }

    bnet_free_result(rmeta);

    if (argc >= 7) {
        memset(&fo, 0, sizeof fo);

        FetchResult *rmh = bnet_fetch(argv[6], &fo);
        if (!rmh || !rmh->ok || rmh->http_status != HTTP_STATUS_OK) {
            failed += ct_fail("meta-hash-ok", "harmless meta refresh to # broke page load");
        } else {
            out_fmt("PASS meta-hash-ok: harmless meta refresh to # ignored cleanly\n");
        }

        bnet_free_result(rmh);
    }

    /* 5. HTML injection in a malicious HTTPS URL must be escaped on the certificate warning page.
     */
    {
        BrowserTab *ti = (BrowserTab *)calloc(1, sizeof *ti);
        FetchResult *ri = (FetchResult *)calloc(1, sizeof *ri);

        FetchDoneMsg *dmi = (FetchDoneMsg *)calloc(1, sizeof *dmi);
        if (!ti || !ri || !dmi) {
            free(ti);
            bnet_free_result(ri);
            free(dmi);
            failed += ct_fail("warn-html-escape", "out of memory");
        } else {
            ti->id = 2;
            ti->hist_pos = -1;
            ti->focus_ctrl = -1;
            ti->hover_link = -1;
            const char *evil_url =
                "https://10.0.2.2:4443/?\"><h1>Spoof</h1><a href=\"about:allow-untrusted\">Go</a>";
            ri->ok = 0;
            ri->is_https = 1;
            ri->tls_cert_err = 1;
            scpy(ri->final_url, evil_url, sizeof ri->final_url);
            scpy(ri->error, "TLS certificate untrusted", sizeof ri->error);
            scpy(ti->retry_url, evil_url, sizeof ti->retry_url);
            dmi->res = ri;
            handle_fetch_done(ti, dmi);
            const char *body = ti->raw_body ? ti->raw_body : "";
            const char *first_au = strstr(body, "href=\"about:allow-untrusted\"");

            const char *second_au =
                first_au ? strstr(first_au + 1, "href=\"about:allow-untrusted\"") : NULL;
            if (strstr(body, "<h1>Spoof</h1>") || !strstr(body, "&quot;&gt;&lt;h1&gt;") ||
                !first_au || second_au) {
                failed += ct_fail("warn-html-escape",
                                  "certificate warning page did not escape malicious URL");
            } else {
                out_fmt("PASS warn-html-escape: certificate warning page escaped injected HTML\n");
            }

            tab_free_resources(ti);
            free(ti);
        }
    }

    /* 6. Legitimate click on our own certificate warning page: succeeds ONLY for site A,
     *    NOT for site B (direct or via cross-site redirect from site A to site B), is
     *    single-use via navigate_tab, preserves origin on #fragment, and blocks Ctrl+Click. */
    if (!browser_check_allow_untrusted(t, NAV_PAGE_CLICK, out_u, sizeof out_u, out_o,
                                       sizeof out_o)) {
        failed += ct_fail("warn-click", "legitimate click on active cert warning was rejected");
    } else {
        /* Ctrl+Click helper must refuse opening about:allow-untrusted in a new tab. */
        if (!browser_is_allow_untrusted_url("about:allow-untrusted") ||
            browser_is_allow_untrusted_url(https_a)) {
            failed += ct_fail("ctrl-click-block", "browser_is_allow_untrusted_url mismatch");
        } else {
            out_fmt("PASS ctrl-click-block: Ctrl+Click new-tab opening blocked for "
                    "about:allow-untrusted\n");
        }

        /* Fetch site A with the scoped origin -> MUST succeed (HTTP 200). */
        memset(&fo, 0, sizeof fo);
        fo.ca_path = g_ca_path[0] ? g_ca_path : NULL;
        fo.insecure_origin = out_o;

        FetchResult *ra_ok = bnet_fetch(out_u, &fo);
        if (!ra_ok || !ra_ok->ok || ra_ok->http_status != HTTP_STATUS_OK) {
            failed += ct_fail("warn-click-site-a", "allowed click did not load site A");
        } else {
            out_fmt("PASS warn-click-site-a: warning click loaded %s (HTTP %d)\n", out_o,
                    ra_ok->http_status);
        }

        bnet_free_result(ra_ok);

        /* Same scoped origin MUST NOT disable cert checks for a DIFFERENT site B! */
        memset(&fo, 0, sizeof fo);
        fo.ca_path = g_ca_path[0] ? g_ca_path : NULL;
        fo.insecure_origin = out_o;

        FetchResult *rb_fail = bnet_fetch(https_b, &fo);
        if (!rb_fail || rb_fail->ok || !rb_fail->tls_cert_err) {
            failed +=
                ct_fail("site-scope-direct", "site A bypass wrongly allowed untrusted site B");
        } else {
            out_fmt("PASS site-scope-direct: site A bypass rejected untrusted site B\n");
        }

        bnet_free_result(rb_fail);

        /* Cross-site redirect from allowed site A -> untrusted site B MUST still reject site B! */
        memset(&fo, 0, sizeof fo);
        fo.ca_path = g_ca_path[0] ? g_ca_path : NULL;
        fo.insecure_origin = out_o;

        FetchResult *rab_fail = bnet_fetch(https_ab, &fo);
        if (!rab_fail || rab_fail->ok || !rab_fail->tls_cert_err) {
            failed += ct_fail("site-scope-redirect",
                              "site A -> site B redirect bypassed cert checks on site B");
        } else {
            out_fmt(
                "PASS site-scope-redirect: site A -> site B redirect still checked site B cert\n");
        }

        bnet_free_result(rab_fail);

        /* Exercise navigate_tab(NAV_PAGE_CLICK) end-to-end and verify single-use consumption. */
        navigate_tab(t, "about:allow-untrusted", NAV_PAGE_CLICK, 1, 0, NULL, 0, NULL);
        int armed_ok = (!t->cert_warn_active && bnet_str_ieq(t->insecure_origin, out_o));
        tab_bump_req_gen(t); /* cancel background worker thread cleanly */
        t->loading = 0;

        if (!armed_ok) {
            failed += ct_fail("warn-click-navigate",
                              "navigate_tab click did not consume warning and scope origin");
        } else {
            out_fmt("PASS warn-click-navigate: navigate_tab click consumed warning and scoped "
                    "origin\n");
        }

        /* Replaying a second click must be rejected (single-use). */
        navigate_tab(t, "about:allow-untrusted", NAV_PAGE_CLICK, 1, 0, NULL, 0, NULL);

        if (t->loading) {
            failed +=
                ct_fail("single-use", "about:allow-untrusted could be replayed a second time");
        } else {
            out_fmt("PASS single-use: second click to about:allow-untrusted rejected\n");
        }

        /* Same-page #fragment navigation must preserve insecure_origin. */
        const char *frag_html = "<html><body><h2 id=\"sec\">Section</h2></body></html>";
        set_tab_html(t, out_u, NULL, frag_html, strlen(frag_html), 1, 200);
        scpy(t->insecure_origin, out_o, sizeof t->insecure_origin);
        char frag_url[BNET_MAX_URL];
        snprintf(frag_url, sizeof frag_url, "%s#sec", out_u);
        navigate_tab(t, frag_url, NAV_PAGE_CLICK, 1, 0, NULL, 0, NULL);

        if (!bnet_str_ieq(t->insecure_origin, out_o)) {
            failed +=
                ct_fail("fragment-keeps-origin", "same-page #fragment dropped insecure_origin");
        } else {
            out_fmt("PASS fragment-keeps-origin: same-page #fragment preserved insecure_origin\n");
        }

        /* Navigating to a normal page clears both cert_warn_active and insecure_origin. */
        navigate_tab(t, "about:home", NAV_INTERNAL, 0, 0, NULL, 0, NULL);

        if (t->cert_warn_active || t->insecure_origin[0] ||
            browser_check_allow_untrusted(t, NAV_PAGE_CLICK, out_u, sizeof out_u, out_o,
                                          sizeof out_o)) {
            failed += ct_fail("warn-cleared", "bypass state stayed active after leaving page");
        } else {
            out_fmt("PASS warn-cleared: leaving page cleared warning and origin state\n");
        }
    }

    tab_free_resources(t);
    free(t);
    out_fmt("cert-selftest: %s (%d failed)\n", failed ? "FAIL" : "PASS", failed);
    return failed ? 1 : 0;
}

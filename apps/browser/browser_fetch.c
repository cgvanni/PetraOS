/* browser_fetch.c -- loading of pages on worker threads, history.
 */
#include "browser_int.h"

typedef struct FetchTask {
    int tab_id;
    LONG gen;
    char url[BNET_MAX_URL];
    int is_post;
    char *post_body;
    size_t post_len;
    unsigned tls_flags;
    char insecure_origin[300];
    int light_page, zoom;
    int view_w, view_h;
    BlhImageSizes *known_images; /* of the page shown before, which often has the same pictures */
    char ca_path[260];
} FetchTask;
int g_js_enabled = 1;

/* ------------------------------------------------------------------ background page fetcher */

static int fetch_is_canceled(void *ctx)
{
    FetchTask *ft = (FetchTask *)ctx;

    if (g_shutting_down) {
        return 1;
    }

    return g_tab_req_gen[ft->tab_id & (TAB_GEN_SLOTS - 1)] != ft->gen;
}

static void fetch_on_status(void *ctx, const char *msg, int pct)
{
    FetchTask *ft = (FetchTask *)ctx;

    if (g_shutting_down || !g_hwnd) {
        return;
    }

    StatusMsg *sm = (StatusMsg *)calloc(1, sizeof *sm);
    if (!sm) {
        return;
    }

    sm->tab_id = ft->tab_id;
    sm->gen = ft->gen;
    sm->pct = pct;
    scpy(sm->text, msg, sizeof sm->text);

    if (!PostMessageA(g_hwnd, WM_FETCH_STATUS, 0, (LPARAM)sm)) {
        free(sm);
    }
}

static void free_fetch_task(FetchTask *ft)
{
    blh_image_sizes_free(ft->known_images);
    free(ft->post_body);
    free(ft);
}

void free_fetch_done_msg(FetchDoneMsg *dm)
{
    if (!dm) {
        return;
    }

    bnet_free_result(dm->res);
    bjs_destroy(dm->js);
    lh_destroy_later(dm->lh);
    free(dm->dom_html);
    free(dm);
}

static DWORD WINAPI fetch_worker_proc(LPVOID param)
{
    FetchTask *ft = (FetchTask *)param;
    FetchOpts fo;
    memset(&fo, 0, sizeof fo);
    fo.method = ft->is_post ? "POST" : "GET";
    fo.post_body = ft->post_body;
    fo.post_len = ft->post_len;
    fo.ca_path = ft->ca_path[0] ? ft->ca_path : NULL;
    fo.tls_flags = ft->tls_flags;
    fo.insecure_origin = ft->insecure_origin[0] ? ft->insecure_origin : NULL;
    fo.is_canceled = fetch_is_canceled;
    fo.cancel_ctx = ft;
    fo.on_status = fetch_on_status;
    fo.status_ctx = ft;

    FetchResult *r = bnet_fetch(ft->url, &fo);

    FetchDoneMsg *dm = (FetchDoneMsg *)calloc(1, sizeof *dm);
    if (dm) {
        dm->res = r;
        BlhCssLoad *css = NULL;

        if (r && r->ok && bnet_result_is_html(r) && !fetch_is_canceled(ft)) {
            BlhCssOpts co;
            memset(&co, 0, sizeof co);
            co.base_url = r->final_url[0] ? r->final_url : ft->url;
            co.ca_path = ft->ca_path[0] ? ft->ca_path : NULL;
            co.tls_flags = ft->tls_flags;
            co.insecure_origin = ft->insecure_origin[0] ? ft->insecure_origin : NULL;
            co.light_theme = ft->light_page;
            co.is_canceled = fetch_is_canceled;
            co.cancel_ctx = ft;
            css = blh_css_begin(&co);
            blh_css_scan(css, r->body, r->body_len);
        }

        if (r && r->ok && bnet_result_is_html(r) && g_js_enabled && bjs_available() &&
            !fetch_is_canceled(ft)) {
            fetch_on_status(ft, "Running scripts...", 85);
            BjsLoadOpts jo;
            memset(&jo, 0, sizeof jo);
            jo.ca_path = ft->ca_path[0] ? ft->ca_path : NULL;
            jo.tls_flags = ft->tls_flags;
            jo.insecure_origin = ft->insecure_origin[0] ? ft->insecure_origin : NULL;
            jo.fetch_external = 1;
            const char *pu = r->final_url[0] ? r->final_url : ft->url;

            dm->js = bjs_create_and_run(pu, r->body ? r->body : "", r->body_len, &jo);
            if (dm->js) {
                dm->dom_html = bjs_serialize_html(dm->js, &dm->dom_html_len);
                bjs_take_navigation(dm->js, dm->js_nav, sizeof dm->js_nav);
            }

            blh_css_scan(css, dm->dom_html, dm->dom_html_len);
        }

        if (css) {
            fetch_on_status(ft, "Loading styles...", 90);
        }

        blh_css_finish(css);

        if (blh_available() && r && r->ok && bnet_result_is_html(r) && !dm->js_nav[0] &&
            !fetch_is_canceled(ft)) {
            fetch_on_status(ft, "Building the page...", 95);
            BlhLoadOpts lo;
            memset(&lo, 0, sizeof lo);
            lo.base_url = r->final_url[0] ? r->final_url : ft->url;
            lo.insecure_origin = ft->insecure_origin[0] ? ft->insecure_origin : NULL;
            lo.light_theme = ft->light_page;
            lo.zoom = ft->zoom;
            lo.viewport_w = ft->view_w;
            lo.viewport_h = ft->view_h;
            lo.known_images = ft->known_images;
            lo.is_canceled = fetch_is_canceled;
            lo.cancel_ctx = ft;
            const char *html = dm->dom_html ? dm->dom_html : (r->body ? r->body : "");
            dm->lh = blh_build(html, dm->dom_html ? dm->dom_html_len : r->body_len, &lo);
        }
    } else {
        bnet_free_result(r);
    }

    WPARAM wp = ((WPARAM)(unsigned)ft->tab_id << 16) | (WPARAM)((unsigned)ft->gen & 0xFFFFu);
    if (fetch_is_canceled(ft) || !g_hwnd || !PostMessageA(g_hwnd, WM_FETCH_DONE, wp, (LPARAM)dm)) {
        free_fetch_done_msg(dm);
    }

    free_fetch_task(ft);
    return 0;
}

static void push_history(BrowserTab *t, const char *url)
{
    if (t->hist_pos >= 0 && t->hist_pos < t->hist_len) {
        t->hist_scroll[t->hist_pos] = t->scroll_y;
    }

    if (t->hist_pos >= 0 && bnet_str_ieq(t->hist[t->hist_pos], url)) {
        return;
    }

    if (t->hist_pos + 1 < t->hist_len) {
        t->hist_len = t->hist_pos + 1;
    }

    if (t->hist_len >= MAX_HIST) {
        memmove(t->hist[0], t->hist[1], (size_t)(MAX_HIST - 1) * sizeof t->hist[0]);
        memmove(&t->hist_scroll[0], &t->hist_scroll[1],
                (size_t)(MAX_HIST - 1) * sizeof t->hist_scroll[0]);
        t->hist_len = MAX_HIST - 1;
    }

    scpy(t->hist[t->hist_len], url, sizeof t->hist[0]);
    t->hist_scroll[t->hist_len] = 0;
    t->hist_pos = t->hist_len++;
}

static void clear_cert_warn(BrowserTab *t)
{
    t->cert_warn_active = 0;
    t->cert_warn_url[0] = 0;
    t->cert_warn_origin[0] = 0;
}

void set_tab_html(BrowserTab *t, const char *url, const char *hdrs, const char *html, size_t len,
                  int is_html, int status)
{
    tab_cancel_build(t);
    bjs_destroy(t->js);
    t->js = NULL;
    free(t->dom_html);
    t->dom_html = NULL;
    t->dom_html_len = 0;
    free(t->raw_headers);
    free(t->raw_body);
    t->raw_headers = hdrs ? _strdup(hdrs) : NULL;
    t->raw_headers_len = hdrs ? strlen(hdrs) : 0;

    t->raw_body = (char *)malloc(len + 1);
    if (t->raw_body) {
        if (len) {
            memcpy(t->raw_body, html, len);
        }

        t->raw_body[len] = 0;
        t->raw_body_len = len;
    } else {
        t->raw_body_len = 0;
    }

    t->raw_is_html = is_html;
    t->http_status = status;
    clear_cert_warn(t);
    t->focus_ctrl = -1;
    t->hover_link = -1;
    t->hover_url[0] = 0;
    clear_page_selection(t);

    if (g_press_tab == t->id) {
        g_press_hit.kind = BLH_HIT_NONE;
    }

    scpy(t->cur_url, url, sizeof t->cur_url);
    url_set_text(t, url);
    relayout_tab(t, 0);
}

static void show_console_page(BrowserTab *t)
{
    const char *clog = (t && t->js) ? bjs_console_log(t->js) : "";
    size_t clen = strlen(clog);
    size_t cap = clen * 6 + 1024;
    char *esc = (char *)malloc(clen * 6 + 32);

    char *html = (char *)malloc(cap);
    if (esc && html) {
        bdoc_html_escape(clog[0] ? clog : "(no console output)", esc, clen * 6 + 32);
        snprintf(html, cap,
                 "<html><head><title>JS Console</title></head><body>"
                 "<h1>JavaScript Console</h1><pre>%s</pre>"
                 "<p><a href=\"about:retry\">Back to page</a> | <a href=\"about:home\">Home</a></p>"
                 "</body></html>",
                 esc);
        scpy(t->retry_url, t->cur_url, sizeof t->retry_url);
        set_tab_html(t, "about:console", NULL, html, strlen(html), 1, 0);
    }

    free(esc);
    free(html);
}

void show_cert_page(BrowserTab *t)
{
    char html[4096], subj[256], iss[256], san[512], det[320], uesc[BNET_MAX_URL];
    bdoc_html_escape(t->cur_url, uesc, sizeof uesc);
    bdoc_html_escape(t->tls_info.cert_subject[0] ? t->tls_info.cert_subject : "(none)", subj,
                     sizeof subj);
    bdoc_html_escape(t->tls_info.cert_issuer[0] ? t->tls_info.cert_issuer : "(none)", iss,
                     sizeof iss);
    bdoc_html_escape(t->tls_info.cert_san[0] ? t->tls_info.cert_san : "(none)", san, sizeof san);
    bdoc_html_escape(t->tls_info.verify_detail[0] ? t->tls_info.verify_detail : "OK", det,
                     sizeof det);
    const char *ver = t->tls_info.version == TLS_VER_1_3
                          ? "TLS 1.3"
                          : (t->tls_info.version == TLS_VER_1_2 ? "TLS 1.2" : "None (Plain HTTP)");
    const char *vst =
        t->tls_info.verify_status == TLS_VERIFIED
            ? "Verified (trusted CA)"
            : (t->tls_info.verify_status == TLS_UNVERIFIED_NO_CA
                   ? "Encrypted (no CA bundle loaded - place PEM bundle at C:\\certs.pem)"
                   : "Verification failed / overridden");
    snprintf(
        html, sizeof html,
        "<html><head><title>Connection Info</title></head><body>"
        "<h1>Connection &amp; Certificate Info</h1>"
        "<p><b>URL:</b> <code>%s</code></p>"
        "<table><tr><th>Field</th><th>Value</th></tr>"
        "<tr><td>Protocol</td><td>%s</td></tr>"
        "<tr><td>Cipher Suite</td><td><code>%s</code></td></tr>"
        "<tr><td>Trust Status</td><td>%s</td></tr>"
        "<tr><td>Detail</td><td>%s</td></tr>"
        "<tr><td>Subject</td><td>%s</td></tr>"
        "<tr><td>Issuer</td><td>%s</td></tr>"
        "<tr><td>SAN</td><td>%s</td></tr>"
        "</table><p><a href=\"about:retry\">Back to page</a> | <a href=\"about:home\">Home</a></p>"
        "</body></html>",
        uesc, ver, t->tls_info.cipher_name[0] ? t->tls_info.cipher_name : "-", vst, det, subj, iss,
        san);
    scpy(t->retry_url, t->cur_url, sizeof t->retry_url);
    set_tab_html(t, "about:cert", NULL, html, strlen(html), 1, 0);
}

int browser_check_allow_untrusted(const BrowserTab *t, NavSource src, char *out_url, size_t url_cap,
                                  char *out_origin, size_t origin_cap)
{
    if (!t || src != NAV_PAGE_CLICK) {
        return 0;
    }

    if (!t->cert_warn_active || !t->cert_warn_url[0] || !t->cert_warn_origin[0]) {
        return 0;
    }

    if (out_url && url_cap) {
        scpy(out_url, t->cert_warn_url, (int)url_cap);
    }

    if (out_origin && origin_cap) {
        scpy(out_origin, t->cert_warn_origin, (int)origin_cap);
    }

    return 1;
}

void navigate_tab(BrowserTab *t, const char *raw_url, NavSource src, int record_hist, int is_post,
                  const char *post_body, size_t post_len, const char *insecure_origin)
{
    if (!t || !raw_url) {
        return;
    }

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
        return;
    }

    if (browser_is_allow_untrusted_url(url)) {
        char target_url[BNET_MAX_URL], target_origin[300];

        if (!bnet_str_ieq(url, "about:allow-untrusted") ||
            !browser_check_allow_untrusted(t, src, target_url, sizeof target_url, target_origin,
                                           sizeof target_origin)) {
            scpy(t->status_text,
                 "Blocked about:allow-untrusted (only allowed from certificate warning click)",
                 sizeof t->status_text);
            mark_dirty(DIRTY_STATUS);
            return;
        }

        clear_cert_warn(t);
        navigate_tab(t, target_url, NAV_INTERNAL, 0, 0, NULL, 0, target_origin);
        return;
    }

    if (bnet_str_ieq(url, "about:retry") && t->retry_url[0]) {
        clear_cert_warn(t);
        t->insecure_origin[0] = 0;
        navigate_tab(t, t->retry_url, NAV_INTERNAL, 0, 0, NULL, 0, NULL);
        return;
    }

    if (bnet_str_ieq(url, "about:cert")) {
        t->insecure_origin[0] = 0;
        show_cert_page(t);
        return;
    }

    if (bnet_str_ieq(url, "about:console")) {
        t->insecure_origin[0] = 0;
        show_console_page(t);
        return;
    }

    if (bnet_str_ieq(url, "about:home") || bnet_str_ieq(url, "about:blank")) {
        t->insecure_origin[0] = 0;
        tab_bump_req_gen(t);
        tab_bump_img_gen(t);
        t->loading = 0;
        t->load_pct = 0;
        t->view_src = 0;
        t->is_https = 0;
        memset(&t->tls_info, 0, sizeof t->tls_info);

        if (record_hist) {
            push_history(t, "about:home");
        }

        size_t hlen = 0;
        const char *hh = bdoc_home_html(&hlen);
        t->scroll_y = 0;
        set_tab_html(t, "about:home", NULL, hh, hlen, 1, 200);
        scpy(t->status_text, "Ready", sizeof t->status_text);
        mark_dirty(DIRTY_ALL);
        return;
    }

    /* Default scheme: http:// for local/IP hosts, https:// for public domains */
    if (!bnet_str_iprefix(url, "http://") && !bnet_str_iprefix(url, "https://") &&
        !bnet_str_iprefix(url, "data:")) {
        char tmp[BNET_MAX_URL];
        int local = bnet_str_iprefix(url, "localhost") || bnet_str_iprefix(url, "127.") ||
                    bnet_str_iprefix(url, "10.") || bnet_str_iprefix(url, "192.168.");
        snprintf(tmp, sizeof tmp, "%s://%s", local ? "http" : "https", url);
        scpy(url, tmp, sizeof url);
    }

    /* Same-page #fragment navigation */
    char cur_base[BNET_MAX_URL], new_base[BNET_MAX_URL], frag[256];
    bnet_split_fragment(t->cur_url, cur_base, sizeof cur_base, NULL, 0);
    bnet_split_fragment(url, new_base, sizeof new_base, frag, sizeof frag);

    if (!is_post && frag[0] && bnet_str_ieq(cur_base, new_base)) {
        int ay = tab_use_lh(t) ? blh_find_anchor(t->lh, frag) : bdoc_find_anchor(&t->doc, frag);
        if (ay >= 0) {
            t->scroll_y = ay - 10;
            scroll_clamp(t);
            scpy(t->cur_url, url, sizeof t->cur_url);
            url_set_text(t, url);
            mark_dirty(DIRTY_ALL);
            return;
        }
    }

    clear_cert_warn(t);

    if (insecure_origin && insecure_origin[0]) {
        scpy(t->insecure_origin, insecure_origin, sizeof t->insecure_origin);
    } else {
        t->insecure_origin[0] = 0;
    }

    if (record_hist) {
        push_history(t, url);
    }

    scpy(t->cur_url, url, sizeof t->cur_url);
    scpy(t->retry_url, url, sizeof t->retry_url);
    scpy(t->pending_frag, frag, sizeof t->pending_frag);
    url_set_text(t, url);
    t->view_src = 0;
    t->loading = 1;
    t->load_pct = 10;
    t->is_https = bnet_str_iprefix(url, "https://");
    snprintf(t->status_text, sizeof t->status_text, "Loading %s...", url);
    mark_dirty(DIRTY_TOOLBAR | DIRTY_STATUS);

    LONG gen = tab_bump_req_gen(t);
    tab_bump_img_gen(t);

    FetchTask *ft = (FetchTask *)calloc(1, sizeof *ft);
    if (!ft) {
        return;
    }

    ft->tab_id = t->id;
    ft->gen = gen;
    scpy(ft->url, url, sizeof ft->url);
    ft->is_post = is_post;

    if (is_post && post_body && post_len > 0) {
        ft->post_body = (char *)malloc(post_len + 1);
        if (ft->post_body) {
            memcpy(ft->post_body, post_body, post_len);
            ft->post_body[post_len] = 0;
            ft->post_len = post_len;
        }
    }

    ft->tls_flags = g_default_tls_flags;

    if (t->insecure_origin[0]) {
        scpy(ft->insecure_origin, t->insecure_origin, sizeof ft->insecure_origin);
    }

    ft->light_page = g_light_page;
    ft->zoom = g_zoom;
    page_view_size(&ft->view_w, &ft->view_h);
    ft->known_images = blh_image_sizes(t->lh);
    scpy(ft->ca_path, g_ca_path, sizeof ft->ca_path);

    HANDLE h = CreateThread(NULL, BUILD_STACK, fetch_worker_proc, ft, 0, NULL);
    if (h) {
        CloseHandle(h);
    } else {
        free_fetch_task(ft);
        t->loading = 0;
        scpy(t->status_text, "Failed to start network worker thread", sizeof t->status_text);
        mark_dirty(DIRTY_TOOLBAR | DIRTY_STATUS);
    }
}

void tab_sync_from_js(BrowserTab *t)
{
    if (!t || !t->js) {
        return;
    }

    char nav[BNET_MAX_URL];

    if (bjs_take_navigation(t->js, nav, sizeof nav) && nav[0]) {
        navigate_tab(t, nav, NAV_SCRIPT, 1, 0, NULL, 0, NULL);
        return;
    }

    if (bjs_is_dirty(t->js)) {
        size_t nlen = 0;

        char *nhtml = bjs_serialize_html(t->js, &nlen);
        if (nhtml) {
            free(t->dom_html);
            t->dom_html = nhtml;
            t->dom_html_len = nlen;

            if (tab_use_lh(t)) {
                start_build(t, 1);
            } else {
                relayout_tab(t, 1);
            }
        }
    }

    if (t == cur_tab()) {
        find_recompute(t);
        update_window_title();
        mark_dirty(DIRTY_ALL);
    }
}

void handle_fetch_done(BrowserTab *t, FetchDoneMsg *dm)
{
    t->loading = 0;
    t->load_pct = 0;

    if (!dm || !dm->res) {
        free_fetch_done_msg(dm);
        scpy(t->status_text, "Out of memory", sizeof t->status_text);
        mark_dirty(DIRTY_ALL);
        return;
    }

    FetchResult *r = dm->res;
    t->is_https = r->is_https;
    t->tls_info = r->tls_info;

    if (!r->ok) {
        char eesc[600], warn_origin[300] = "";
        const char *fail_url = r->final_url[0] ? r->final_url : t->cur_url;
        int can_allow =
            r->tls_cert_err && bnet_url_origin(fail_url, warn_origin, sizeof warn_origin);
        t->insecure_origin[0] = 0;
        bdoc_html_escape(r->error[0] ? r->error : "Unknown network error", eesc, sizeof eesc);
        size_t ucap = strlen(fail_url) * 6 + 32;
        char *uesc = (char *)malloc(ucap);
        char *http_esc = NULL;
        size_t http_alt_cap = 64;

        if (bnet_str_iprefix(fail_url, "https://")) {
            size_t hcap = strlen(fail_url + 8) * 6 + 32;

            http_esc = (char *)malloc(hcap);
            if (http_esc) {
                bdoc_html_escape(fail_url + 8, http_esc, hcap);
                http_alt_cap = strlen(http_esc) + 64;
            }
        }

        char *http_alt = (char *)calloc(1, http_alt_cap);

        if (uesc) {
            bdoc_html_escape(fail_url, uesc, ucap);
        }

        if (http_alt && http_esc) {
            snprintf(http_alt, http_alt_cap, " | <a href=\"http://%s\">Try plain HTTP</a>",
                     http_esc);
        }

        const char *untrusted_link =
            can_allow ? " | <a href=\"about:allow-untrusted\">Proceed anyway (untrusted)</a>" : "";
        size_t html_cap =
            (uesc ? strlen(uesc) : 0) + strlen(eesc) + (http_alt ? strlen(http_alt) : 0) + 1024;
        char *err_html = (char *)malloc(html_cap);
        int showed_warn = 0;

        if (err_html) {
            snprintf(
                err_html, html_cap,
                "<html><head><title>Connection Error</title></head><body>"
                "<h1>Could Not Load Page</h1>"
                "<p><b>Address:</b> <code>%s</code></p>"
                "<blockquote><b>Error:</b> %s</blockquote>"
                "<p><a href=\"about:retry\">Retry</a>%s%s | <a href=\"about:home\">Home</a></p>"
                "</body></html>",
                uesc ? uesc : "", eesc, http_alt ? http_alt : "", untrusted_link);
            set_tab_html(t, fail_url, NULL, err_html, strlen(err_html), 1, 0);
            showed_warn = 1;
        }

        free(err_html);
        free(http_alt);
        free(http_esc);
        free(uesc);

        if (can_allow && showed_warn) {
            t->cert_warn_active = 1;
            scpy(t->cert_warn_url, fail_url, sizeof t->cert_warn_url);
            scpy(t->cert_warn_origin, warn_origin, sizeof t->cert_warn_origin);
        }

        scpy(t->status_text, r->error, sizeof t->status_text);
        free_fetch_done_msg(dm);
        return;
    }

    clear_cert_warn(t);

    tab_cancel_build(t);
    bjs_destroy(t->js);
    t->js = dm->js;
    dm->js = NULL;
    free(t->dom_html);
    t->dom_html = dm->dom_html;
    t->dom_html_len = dm->dom_html_len;
    dm->dom_html = NULL;
    dm->dom_html_len = 0;

    free(t->raw_headers);
    free(t->raw_body);
    t->raw_headers = r->headers;
    r->headers = NULL;
    t->raw_headers_len = r->headers_len;
    t->raw_body = r->body;
    r->body = NULL;
    t->raw_body_len = r->body_len;
    t->raw_is_html = bnet_result_is_html(r);
    t->http_status = r->http_status;
    t->js_resume_ms = 0.0;
    t->focus_ctrl = -1;
    t->hover_link = -1;
    t->hover_url[0] = 0;
    clear_page_selection(t);

    if (g_press_tab == t->id) {
        g_press_hit.kind = BLH_HIT_NONE;
    }

    if (r->final_url[0]) {
        scpy(t->cur_url, r->final_url, sizeof t->cur_url);
        scpy(t->retry_url, r->final_url, sizeof t->retry_url);
        url_set_text(t, r->final_url);

        if (t->hist_pos >= 0 && t->hist_pos < t->hist_len) {
            scpy(t->hist[t->hist_pos], r->final_url, sizeof t->hist[0]);
        }
    }

    if (dm->js_nav[0]) {
        navigate_tab(t, dm->js_nav, NAV_SCRIPT, 1, 0, NULL, 0, NULL);
        free_fetch_done_msg(dm);
        return;
    }

    t->scroll_y = 0;

    if (dm->lh) {
        BrowserLH *lh = dm->lh;
        dm->lh = NULL;
        tab_show_lh(t, lh, 0);

        if (t->view_src) {
            relayout_tab(t, 1); /* the source view was opened during the load */
        }
    } else {
        relayout_tab(t, 0);
    }

    if (t->pending_frag[0]) {
        int ay = tab_use_lh(t) ? blh_find_anchor(t->lh, t->pending_frag)
                               : bdoc_find_anchor(&t->doc, t->pending_frag);
        if (ay >= 0) {
            t->scroll_y = ay - 10;
            scroll_clamp(t);
        }

        t->pending_frag[0] = 0;
    }

    if (t->raw_is_html && !t->view_src && !tab_use_lh(t)) {
        start_tab_images(t);
    }

    const char *tls_tag =
        r->is_https ? (r->tls_info.version == 0x0304 ? " | TLS 1.3" : " | TLS 1.2") : "";
    char js_tag[32] = "";

    if (t->js && bjs_script_count(t->js) > 0) {
        snprintf(js_tag, sizeof js_tag, " | JS(%d)", bjs_script_count(t->js));
    }

    snprintf(t->status_text, sizeof t->status_text, "HTTP %d | %.1f KB | %.0f ms%s%s",
             r->http_status, (double)t->raw_body_len / 1024.0, r->elapsed_ms, tls_tag, js_tag);
    free_fetch_done_msg(dm);
    mark_dirty(DIRTY_ALL);
}

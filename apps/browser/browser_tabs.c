/* browser_tabs.c -- tabs: documents and their builds, layout, images, opening and closing.
 */
#include "browser_int.h"

typedef struct ImgTask {
    int tab_id;
    LONG img_gen;
    int img_idx;
    char url[BNET_MAX_URL];
    char ca_path[260];
    unsigned tls_flags;
    char insecure_origin[300];
} ImgTask;

/* ------------------------------------------------------------------ globals */
HWND g_hwnd;
int g_zoom = 0;       /* -1 compact, 0 normal, +1 large */
int g_light_page = 1; /* 0 dark Catppuccin, 1 light canvas (default) */
char g_ca_path[260];  /* optional --ca override */
unsigned g_default_tls_flags = 0;

BrowserTab *g_tabs[MAX_TABS];
int g_ntabs = 0;
int g_cur_tab = 0;
static int g_next_tab_id = 1;
volatile LONG g_tab_req_gen[TAB_GEN_SLOTS];
volatile LONG g_tab_img_gen[TAB_GEN_SLOTS];
volatile LONG g_tab_build_gen[TAB_GEN_SLOTS];
volatile LONG g_shutting_down = 0;

ToolBtn g_btns[8];
int g_nbtns;
int g_hover_btn = -1;
RECT g_url_rect;
RECT g_sec_rect;
int g_url_focus = 0;
int g_url_drag = 0;

/* Find-in-page overlay */
int g_find_open = 0;
char g_find_q[128];
UiEdit g_find_edit;
int g_find_hits[MAX_FIND];
int g_find_nhits = 0;
int g_find_cur = -1;

/* Scrollbar & selection drag */
int g_sb_drag = 0, g_sb_drag_y = 0, g_sb_drag_scroll = 0;
int g_page_sel_drag = 0;
/* Last press of the left button on a litehtml page */
BlhHit g_press_hit;
int g_press_tab = -1, g_press_x, g_press_y, g_press_moved;
DWORD g_press_tick;
int g_hover_x, g_hover_y; /* mouse position on a litehtml page */
double g_hover_next_ms;   /* bnet_now_ms() time of the next search for a link there */
int g_drag_x, g_drag_y;   /* mouse position while g_page_sel_drag */
HDC g_bb_dc;
HBITMAP g_bb_bmp, g_bb_old;
unsigned int *g_bb_px;
int g_bb_w, g_bb_h;
unsigned g_dirty = DIRTY_ALL;

/* ------------------------------------------------------------------ navigation & layout */

const char *tab_title(const BrowserTab *t)
{
    if (!t) {
        return "";
    }

    if (t->js && !t->view_src) {
        const char *jt = bjs_title(t->js);
        if (jt && jt[0]) {
            return jt;
        }
    }

    if (tab_use_lh(t)) {
        const char *lt = blh_title(t->lh);
        if (lt && lt[0]) {
            return lt;
        }
    }

    return t->doc.page_title;
}

void update_window_title(void)
{
    BrowserTab *t = cur_tab();
    if (!g_hwnd || !t) {
        return;
    }

    char title[320];

    const char *pt = tab_title(t);
    if (pt && pt[0]) {
        snprintf(title, sizeof title, "Browser - %s", pt);
    } else if (t->cur_url[0]) {
        snprintf(title, sizeof title, "Browser - %s", t->cur_url);
    } else {
        scpy(title, "Browser", sizeof title);
    }

    SetWindowTextA(g_hwnd, title);
}

void find_recompute(BrowserTab *t)
{
    g_find_nhits = 0;
    g_find_cur = -1;

    if (!t || !g_find_open || g_find_edit.len <= 0) {
        return;
    }

    if (tab_use_lh(t)) {
        g_find_nhits = blh_find_matches(t->lh, g_find_q, g_find_hits, MAX_FIND);
        if (g_find_nhits > 0) {
            g_find_cur = 0;
        }

        return;
    }

    for (int i = 0; i < t->doc.nruns && g_find_nhits < MAX_FIND; i++) {
        const Run *r = &t->doc.runs[i];
        if (r->len <= 0) {
            continue;
        }

        const char *txt = bdoc_run_text(&t->doc, r);
        if (bnet_str_icontains(txt, g_find_q)) {
            g_find_hits[g_find_nhits++] = i;
        }
    }

    if (g_find_nhits > 0) {
        g_find_cur = 0;
    }
}

void scroll_to_run(BrowserTab *t, int run_or_y)
{
    if (!t) {
        return;
    }

    int view_h = g_ch - chrome_top_h() - STATUS_H;
    int ry = 0;

    if (tab_use_lh(t)) {
        ry = run_or_y;
    } else {
        if (run_or_y < 0 || run_or_y >= t->doc.nruns) {
            return;
        }

        ry = t->doc.runs[run_or_y].y;
    }

    if (ry < t->scroll_y + 20 || ry > t->scroll_y + view_h - 40) {
        t->scroll_y = ry - view_h / 3;
        scroll_clamp(t);
    }
}

DWORD WINAPI lh_destroy_thread(LPVOID param)
{
    blh_destroy((BrowserLH *)param);
    return 0;
}

static const char *tab_html(const BrowserTab *t, size_t *len)
{
    *len = t->dom_html ? t->dom_html_len : t->raw_body_len;
    return t->dom_html ? t->dom_html : (t->raw_body ? t->raw_body : "");
}

/* Shows lh in place of the document of the tab. adopt_flags: BLH_ADOPT_... */
void tab_show_lh(BrowserTab *t, BrowserLH *lh, int adopt_flags)
{
    int view_w, view_h;
    int adopted = blh_adopt(lh, t->lh, adopt_flags);
    lh_destroy_later(t->lh);
    t->lh = lh;

    if (tab_use_lh(t)) {
        if (!(adopted & BLH_ADOPTED_IMAGES)) {
            start_tab_images(t);
        }

        page_view_size(&view_w, &view_h);

        if ((adopted & BLH_ADOPTED_NEW_SIZES) || !blh_view_is(lh, view_w, view_h)) {
            tab_layout_images(t);
        }

        if (blh_needs_build(lh, g_zoom, g_light_page)) {
            start_build(t, 0);
        }
    }

    scroll_clamp(t);

    if (t == cur_tab()) {
        find_recompute(t);
        update_window_title();
        mark_dirty(DIRTY_ALL);
    }
}

/* Builds the document of the tab on this thread. */
static void tab_build_here(BrowserTab *t)
{
    BlhLoadOpts lo;
    size_t len;
    const char *html = tab_html(t, &len);
    memset(&lo, 0, sizeof lo);
    lo.base_url = t->cur_url;
    lo.insecure_origin = t->insecure_origin[0] ? t->insecure_origin : NULL;
    lo.light_theme = g_light_page;
    lo.zoom = g_zoom;
    page_view_size(&lo.viewport_w, &lo.viewport_h);

    BrowserLH *lh = blh_build(html, len, &lo);
    if (lh) {
        tab_show_lh(t, lh, 0);
    }
}

static int build_is_canceled(void *ctx)
{
    const BuildTask *bt = (const BuildTask *)ctx;
    return g_shutting_down || g_tab_build_gen[bt->tab_id & (TAB_GEN_SLOTS - 1)] != bt->gen;
}

static DWORD WINAPI build_thread(LPVOID param)
{
    BuildTask *bt = (BuildTask *)param;
    BlhLoadOpts lo;
    memset(&lo, 0, sizeof lo);
    lo.base_url = bt->base_url;
    lo.insecure_origin = bt->insecure_origin[0] ? bt->insecure_origin : NULL;
    lo.light_theme = bt->light_page;
    lo.zoom = bt->zoom;
    lo.viewport_w = bt->view_w;
    lo.viewport_h = bt->view_h;
    lo.known_images = bt->known_images;
    lo.is_canceled = build_is_canceled;
    lo.cancel_ctx = bt;
    double t0 = bnet_now_ms();
    bt->lh = blh_build(bt->html, bt->html_len, &lo);
    bt->ms = bnet_now_ms() - t0;

    if (build_is_canceled(bt) || !PostMessageA(g_hwnd, WM_BUILD_DONE, 0, (LPARAM)bt)) {
        free_build_task(bt);
    }

    return 0;
}

/* Builds the document of the tab in the background. new_html: a script changed the HTML; if a
 * build is running then, the next one starts after it, so that a page that changes constantly
 * is still updated. Otherwise the zoom or the theme changed, and a running build is canceled. */
void start_build(BrowserTab *t, int new_html)
{
    if (new_html && t->building) {
        t->build_due = 1;
        return;
    }

    new_html |= t->build_new_html;
    tab_cancel_build(t);

    size_t len;
    const char *html = tab_html(t, &len);

    BuildTask *bt = (BuildTask *)calloc(1, sizeof *bt);
    if (bt) {
        bt->html = (char *)malloc(len + 1);
    }

    if (!bt || !bt->html) {
        free(bt);
        return;
    }

    memcpy(bt->html, html, len);
    bt->html[len] = 0;
    bt->html_len = len;
    bt->tab_id = t->id;
    bt->gen = t->build_gen;
    scpy(bt->base_url, t->cur_url, sizeof bt->base_url);
    scpy(bt->insecure_origin, t->insecure_origin, sizeof bt->insecure_origin);
    bt->light_page = g_light_page;
    bt->zoom = g_zoom;
    page_view_size(&bt->view_w, &bt->view_h);
    bt->known_images = blh_image_sizes(t->lh);
    bt->adopt_flags = BLH_ADOPT_SAME_PAGE | (new_html ? 0 : BLH_ADOPT_INPUT);
    t->building = 1;
    t->build_new_html = new_html;

    HANDLE h = CreateThread(NULL, BUILD_STACK, build_thread, bt, 0, NULL);
    if (h) {
        CloseHandle(h);
    } else {
        free_build_task(bt);
        tab_cancel_build(t);
    }

    mark_dirty(DIRTY_STATUS);
}

void handle_build_done(BrowserTab *t, BuildTask *bt)
{
    int due = t->build_due;
    t->building = t->build_new_html = t->build_due = 0;

    /* Page timers get as much time as the builds they cause. */
    double resume = bnet_now_ms() + bt->ms;
    if (t->js_resume_ms < resume) {
        t->js_resume_ms = resume;
    }

    if (bt->lh) {
        BrowserLH *lh = bt->lh;
        bt->lh = NULL;
        tab_show_lh(t, lh, bt->adopt_flags);
    }

    if (due) {
        start_build(t, 1);
    }

    mark_dirty(DIRTY_STATUS);
}

void relayout_tab(BrowserTab *t, int keep_images)
{
    if (!t) {
        return;
    }

    t->layout_stale = 0;

    if (blh_available() && t->raw_is_html && !t->view_src) {
        int view_w, view_h;
        page_view_size(&view_w, &view_h);

        if (!t->lh || !keep_images) {
            tab_build_here(t);
        } else if (blh_needs_build(t->lh, g_zoom, g_light_page)) {
            start_build(t, 0);
        } else {
            if (t->building && !t->build_new_html) {
                tab_cancel_build(t); /* changed back */
            }

            if (!blh_view_is(t->lh, view_w, view_h)) {
                blh_relayout(t->lh, view_w, view_h);
            }
        }
    } else {
        HDC dc = g_hwnd ? GetDC(g_hwnd) : NULL;
        bdoc_clear(&t->doc, keep_images);

        if (t->view_src || !t->raw_is_html) {
            bdoc_layout_plain_text(&t->doc, dc, &g_fonts, t->raw_headers, t->raw_headers_len,
                                   t->raw_body ? t->raw_body : "", t->raw_body_len, g_cw,
                                   t->view_src);
        } else {
            const char *src = t->dom_html ? t->dom_html : (t->raw_body ? t->raw_body : "");
            size_t slen = t->dom_html ? t->dom_html_len : t->raw_body_len;
            bdoc_layout_html(&t->doc, dc, &g_fonts, t->cur_url, src, slen, g_cw, 0);
        }

        if (dc) {
            ReleaseDC(g_hwnd, dc);
        }
    }

    scroll_clamp(t);

    if (t == cur_tab()) {
        find_recompute(t);
        update_window_title();
        mark_dirty(DIRTY_ALL);
    }
}

/* ------------------------------------------------------------------ background image pool */
#define IMG_POOL_WORKERS 2
#define IMG_QUEUE_CAP    64

static SRWLOCK g_imgq_lock = SRWLOCK_INIT;
static ImgTask *g_imgq[IMG_QUEUE_CAP];
static int g_imgq_head = 0, g_imgq_tail = 0, g_imgq_count = 0;
HANDLE g_imgq_ev = NULL;
static HANDLE g_img_workers[IMG_POOL_WORKERS];
static int g_img_workers_started = 0;

static int img_is_canceled(void *ctx)
{
    ImgTask *it = (ImgTask *)ctx;

    if (g_shutting_down) {
        return 1;
    }

    return g_tab_img_gen[it->tab_id & (TAB_GEN_SLOTS - 1)] != it->img_gen;
}

static void img_process_task(ImgTask *it)
{
    if (!it || img_is_canceled(it)) {
        free(it);
        return;
    }

    ImgReadyMsg *m = (ImgReadyMsg *)calloc(1, sizeof *m);
    if (!m) {
        free(it);
        return;
    }

    m->tab_id = it->tab_id;
    m->img_gen = it->img_gen;
    m->img_idx = it->img_idx;

    FetchOpts fo;
    memset(&fo, 0, sizeof fo);
    fo.max_body = 2 * 1024 * 1024;
    fo.no_meta_refresh = 1;
    fo.ca_path = it->ca_path[0] ? it->ca_path : NULL;
    fo.tls_flags = it->tls_flags;
    fo.insecure_origin = it->insecure_origin[0] ? it->insecure_origin : NULL;
    fo.is_canceled = img_is_canceled;
    fo.cancel_ctx = it;

    FetchResult *r = bnet_fetch(it->url, &fo);
    if (r && r->ok && r->body && r->body_len > 0 && !img_is_canceled(it)) {
        if (bdoc_decode_image_bytes((const unsigned char *)r->body, r->body_len, &m->im)) {
            m->ok = 1;
        }
    }

    bnet_free_result(r);

    if (g_shutting_down || !g_hwnd || !PostMessageA(g_hwnd, WM_IMG_READY, 0, (LPARAM)m)) {
        bdoc_free_image_pixels(&m->im);
        free(m);
    }

    free(it);
}

static DWORD WINAPI img_pool_worker(LPVOID param)
{
    (void)param;
    while (!g_shutting_down) {
        ImgTask *it = NULL;
        AcquireSRWLockExclusive(&g_imgq_lock);
        while (g_imgq_count > 0) {
            ImgTask *cand = g_imgq[g_imgq_head];
            g_imgq[g_imgq_head] = NULL;
            g_imgq_head = (g_imgq_head + 1) % IMG_QUEUE_CAP;
            g_imgq_count--;

            if (cand && !img_is_canceled(cand)) {
                it = cand;
                break;
            }

            free(cand);
        }

        if (g_imgq_count == 0 && g_imgq_ev && !g_shutting_down) {
            ResetEvent(g_imgq_ev);
        }

        ReleaseSRWLockExclusive(&g_imgq_lock);

        if (it) {
            img_process_task(it);
        } else if (g_imgq_ev) {
            WaitForSingleObject(g_imgq_ev, 500);
        } else {
            Sleep(50);
        }
    }
    return 0;
}

static int img_pool_enqueue(ImgTask *it)
{
    if (!it || g_shutting_down) {
        free(it);
        return 0;
    }

    AcquireSRWLockExclusive(&g_imgq_lock);

    if (!g_imgq_ev) {
        g_imgq_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    }

    if (!g_img_workers_started && g_imgq_ev) {
        g_img_workers_started = 1;
        for (int i = 0; i < IMG_POOL_WORKERS; i++) {
            g_img_workers[i] = CreateThread(NULL, 1024 * 1024, img_pool_worker, NULL, 0, NULL);
        }
    }

    /* Reclaim canceled entries if the queue is full before dropping. */
    if (g_imgq_count >= IMG_QUEUE_CAP) {
        int kept = 0;
        ImgTask *tmp[IMG_QUEUE_CAP];
        while (g_imgq_count > 0) {
            ImgTask *cand = g_imgq[g_imgq_head];
            g_imgq[g_imgq_head] = NULL;
            g_imgq_head = (g_imgq_head + 1) % IMG_QUEUE_CAP;
            g_imgq_count--;

            if (cand && !img_is_canceled(cand)) {
                tmp[kept++] = cand;
            } else {
                free(cand);
            }
        }
        g_imgq_head = 0;
        g_imgq_tail = kept % IMG_QUEUE_CAP;
        g_imgq_count = kept;
        for (int i = 0; i < kept; i++) {
            g_imgq[i] = tmp[i];
        }
    }

    int ok = 0;

    if (g_imgq_count < IMG_QUEUE_CAP && g_imgq_ev) {
        g_imgq[g_imgq_tail] = it;
        g_imgq_tail = (g_imgq_tail + 1) % IMG_QUEUE_CAP;
        g_imgq_count++;
        SetEvent(g_imgq_ev);
        ok = 1;
    }

    ReleaseSRWLockExclusive(&g_imgq_lock);

    if (!ok) {
        free(it);
    }

    return ok;
}

/* Delivered pictures that change the layout are collected for this long, and for at
 * least four times the duration of the last such layout, so that layouts take at most
 * a fifth of the window thread's time while pictures arrive. */
#define IMG_LAYOUT_MIN_MS 300.0

void tab_layout_images(BrowserTab *t)
{
    t->img_layout_due = 0;

    if (!tab_use_lh(t)) {
        return;
    }

    int view_w, view_h;
    page_view_size(&view_w, &view_h);
    double t0 = bnet_now_ms();
    blh_relayout(t->lh, view_w, view_h);
    t->layout_ms = bnet_now_ms() - t0;
    scroll_clamp(t);

    if (t == cur_tab()) {
        mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
    }
}

void tab_image_delivered(BrowserTab *t, int changes_layout)
{
    if (t->imgs_left > 0) {
        t->imgs_left--;
    }

    int first = changes_layout && !t->img_layout_due;

    if (changes_layout) {
        t->img_layout_due = 1;
    }

    if (t->img_layout_due && t->imgs_left == 0) {
        tab_layout_images(t);
    } else if (first) {
        double ms = t->layout_ms * 4.0;
        if (ms < IMG_LAYOUT_MIN_MS) {
            ms = IMG_LAYOUT_MIN_MS;
        }

        SetTimer(g_hwnd, IDT_IMG_LAYOUT, (UINT)ms, NULL);
    }
}

void start_tab_images(BrowserTab *t)
{
    LONG gen = tab_bump_img_gen(t);
    int launched = 0;
    t->imgs_left = 0;
    t->img_layout_due = 0;

    if (tab_use_lh(t)) {
        int n = blh_image_count(t->lh);
        for (int i = 0; i < n && launched < 24; i++) {
            if (blh_image_state(t->lh, i) != BLH_IMG_PENDING) {
                continue;
            }

            const char *u = blh_image_url(t->lh, i);
            if (!u || !u[0]) {
                continue;
            }

            blh_image_set_state(t->lh, i, BLH_IMG_LOADING);

            ImgTask *it = (ImgTask *)calloc(1, sizeof *it);
            if (!it) {
                break;
            }

            it->tab_id = t->id;
            it->img_gen = gen;
            it->img_idx = i;
            scpy(it->url, u, sizeof it->url);
            scpy(it->ca_path, g_ca_path, sizeof it->ca_path);
            it->tls_flags = g_default_tls_flags;

            if (t->insecure_origin[0]) {
                scpy(it->insecure_origin, t->insecure_origin, sizeof it->insecure_origin);
            }

            if (img_pool_enqueue(it)) {
                launched++;
            } else {
                blh_image_set_state(t->lh, i, BLH_IMG_FAILED);
            }
        }
        t->imgs_left = launched;
        return;
    }

    for (int i = 0; i < t->doc.nimgs && launched < 24; i++) {
        DocImage *im = &t->doc.imgs[i];
        if (im->state != IMG_PENDING || !im->url[0]) {
            continue;
        }

        ImgTask *it = (ImgTask *)calloc(1, sizeof *it);
        if (!it) {
            break;
        }

        it->tab_id = t->id;
        it->img_gen = gen;
        it->img_idx = i;
        scpy(it->url, im->url, sizeof it->url);
        scpy(it->ca_path, g_ca_path, sizeof it->ca_path);
        it->tls_flags = g_default_tls_flags;

        if (t->insecure_origin[0]) {
            scpy(it->insecure_origin, t->insecure_origin, sizeof it->insecure_origin);
        }

        if (img_pool_enqueue(it)) {
            launched++;
        } else {
            im->state = IMG_FAILED;
        }
    }
}

/* ------------------------------------------------------------------ tab management */

BrowserTab *tab_create(const char *start_url)
{
    if (g_ntabs >= MAX_TABS) {
        return NULL;
    }

    BrowserTab *t = (BrowserTab *)calloc(1, sizeof *t);
    if (!t) {
        return NULL;
    }

    t->id = g_next_tab_id++;
    tab_bump_req_gen(t);
    tab_bump_img_gen(t);
    t->hist_pos = -1;
    t->focus_ctrl = -1;
    t->hover_link = -1;
    g_tabs[g_ntabs] = t;
    g_cur_tab = g_ntabs++;
    navigate_tab(t, start_url ? start_url : "about:home", NAV_TYPED, 1, 0, NULL, 0, NULL);
    return t;
}

void tab_free_resources(BrowserTab *t)
{
    if (!t) {
        return;
    }

    tab_bump_req_gen(t);
    tab_bump_img_gen(t);
    tab_cancel_build(t);
    bjs_destroy(t->js);
    t->js = NULL;
    lh_destroy_later(t->lh);
    t->lh = NULL;
    free(t->dom_html);
    t->dom_html = NULL;
    bdoc_clear(&t->doc, 0);
    free(t->doc.runs);
    free(t->doc.arena);
    free(t->doc.links);
    free(t->doc.forms);
    free(t->doc.ctrls);
    free(t->doc.anchors);
    free(t->raw_headers);
    free(t->raw_body);
    free(t);
}

void tab_close(int idx)
{
    if (idx < 0 || idx >= g_ntabs) {
        return;
    }

    tab_free_resources(g_tabs[idx]);
    for (int i = idx; i + 1 < g_ntabs; i++) {
        g_tabs[i] = g_tabs[i + 1];
    }
    g_ntabs--;

    if (g_ntabs == 0) {
        PostMessageA(g_hwnd, WM_CLOSE, 0, 0);
        return;
    }

    if (g_cur_tab >= g_ntabs) {
        g_cur_tab = g_ntabs - 1;
    }

    find_recompute(cur_tab());
    update_window_title();
    mark_dirty(DIRTY_ALL);
}

void tab_switch(int idx)
{
    if (idx < 0 || idx >= g_ntabs || idx == g_cur_tab) {
        return;
    }

    g_cur_tab = idx;
    g_url_focus = 0;

    if (cur_tab()->layout_stale) {
        relayout_tab(cur_tab(), 1);
    }

    find_recompute(cur_tab());
    update_window_title();
    mark_dirty(DIRTY_ALL);
}

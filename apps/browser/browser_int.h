/* browser_int.h -- shared by the files of the browser window.
 */
/* browser.c - minimalist HTTP/1.1 + HTTPS (TLS 1.3/1.2) GUI web browser for
 * PetraOS and Windows.
 *
 * browser [address]                        open GUI window (default: about:home)
 * browser --dump [--ca <file>] [--insecure] <address>
 *                                          headless 80-column text layout dump
 */
#pragma once
#define _CRT_SECURE_NO_WARNINGS
#define MINI_HAVE_CRT
#define UI_STATE __declspec(selectany)
#include "browser_net.h"
#include "browser_doc.h"
#include "browser_js.h"
#include "browser_lh.h"
#include "browser_font.h"
#include "ui_kit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WM_FETCH_DONE   (WM_APP + 1)
#define WM_FETCH_STATUS (WM_APP + 2)
#define WM_IMG_READY    (WM_APP + 3)
#define WM_BUILD_DONE   (WM_APP + 4)
#define IDT_IMG_LAYOUT  2

#define TOOLBAR_H   44
#define TABBAR_H    28
#define STATUS_H    24
#define MAX_TABS    8
#define MAX_HIST    64
#define MAX_FIND    256

enum { ID_BACK = 1, ID_FWD, ID_RELOAD, ID_HOME, ID_GO, ID_SRC, ID_THEME };

typedef enum NavSource {
    NAV_TYPED      = 0, /* address bar, Go button, startup URL, new tab */
    NAV_PAGE_CLICK = 1, /* direct user click on a link in the currently displayed page */
    NAV_FORM       = 2, /* HTML form submission */
    NAV_SCRIPT     = 3, /* JavaScript location/navigation */
    NAV_INTERNAL   = 4  /* Back/Forward/Reload/Home or internal retry */
} NavSource;

typedef struct ToolBtn {
    RECT r;
    int  id;
    char label[16];
    int  enabled;
    int  active;
} ToolBtn;

/* Builds the document of a tab again, after its HTML, the zoom or the theme changed. The
 * thread posts it back with the result as WM_BUILD_DONE. */
typedef struct BuildTask {
    int            tab_id;
    LONG           gen;
    char          *html;
    size_t         html_len;
    char           base_url[BNET_MAX_URL];
    char           insecure_origin[300];
    int            light_page, zoom, view_w, view_h;
    BlhImageSizes *known_images;
    int            adopt_flags;
    BrowserLH     *lh;              /* result; NULL if the build failed */
    double         ms;
} BuildTask;

typedef struct ImgReadyMsg {
    int      tab_id;
    LONG     img_gen;
    int      img_idx;
    int      ok;
    DocImage im;
} ImgReadyMsg;

typedef struct StatusMsg {
    int  tab_id;
    LONG gen;
    int  pct;
    char text[256];
} StatusMsg;

typedef struct FetchDoneMsg {
    FetchResult *res;
    BrowserJs   *js;
    char        *dom_html;
    size_t       dom_html_len;
    BrowserLH   *lh;                /* the page laid out, or NULL */
    char         js_nav[BNET_MAX_URL];  /* address a script of the page went to, or "" */
} FetchDoneMsg;

typedef struct BrowserTab {
    int        id;
    DocState   doc;
    BrowserLH *lh;
    BrowserJs *js;
    char      *dom_html;
    size_t     dom_html_len;
    char       hover_url[BNET_MAX_URL];
    char       cur_url[BNET_MAX_URL];
    char     pending_frag[256];
    char     retry_url[BNET_MAX_URL];
    char     url_edit[BNET_MAX_URL];
    int      url_len, url_cur, url_sel_a, url_sel_b;
    char     status_text[512];

    char     hist[MAX_HIST][BNET_MAX_URL];
    int      hist_scroll[MAX_HIST];
    int      hist_len, hist_pos;

    volatile LONG req_gen;
    volatile LONG img_gen;
    int      loading;
    int      load_pct;
    int      view_src;
    int      is_https;
    int      cert_warn_active;          /* 1 ONLY while showing our own cert warning page */
    char     cert_warn_url[BNET_MAX_URL];
    char     cert_warn_origin[300];     /* "host:port" that triggered the cert warning */
    char     insecure_origin[300];      /* "host:port" allowed for this load & same-origin subresources */
    TlsInfo  tls_info;

    char    *raw_headers;
    size_t   raw_headers_len;
    char    *raw_body;
    size_t   raw_body_len;
    int      raw_is_html;
    int      http_status;

    int      scroll_y;
    int      focus_ctrl;
    int      hover_link;
    int      sel_active, sel_r0, sel_r1;

    int      imgs_left;          /* pictures requested by start_tab_images() and not delivered yet */
    int      img_layout_due;     /* a delivered picture changes the layout, which was not redone yet */
    double   layout_ms;          /* duration of the last layout for pictures */
    double   js_resume_ms;       /* bnet_now_ms() time before which page timers do not run */
    int      layout_stale;       /* size, zoom or theme changed since the last relayout_tab() */

    volatile LONG build_gen;
    int      building;           /* a BuildTask of this tab is running */
    int      build_new_html;     /* that build is for HTML changed by a script */
    int      build_due;          /* the HTML changed again since that build began */
} BrowserTab;

/* Lock-free tab generation table read by worker threads (never dereferences g_tabs[]). */
#define TAB_GEN_SLOTS 256

/* Persistent 32-bit top-down DIB back buffer */
#define DIRTY_TOOLBAR 1
#define DIRTY_PAGE    2
#define DIRTY_STATUS  4
#define DIRTY_ALL     (DIRTY_TOOLBAR | DIRTY_PAGE | DIRTY_STATUS)

/* ------------------------------------------------------------------ documents and their builds
 *
 * A long page takes seconds to build. Pages from the network are built by the thread that
 * fetched them, later versions (zoom, theme, changes by scripts) by a thread of their own,
 * while the window shows and scrolls the version before. Only the small pages of the browser
 * itself are built by the window's thread. */

#define BUILD_STACK (4 * 1024 * 1024)   /* as the window's thread: layout recurses with the page's nesting */

/* browser_tabs.c */
extern HWND g_hwnd;
extern int g_zoom;
extern int g_light_page;
extern char g_ca_path[260];
extern unsigned g_default_tls_flags;
extern BrowserTab *g_tabs[MAX_TABS];
extern int g_ntabs;
extern int g_cur_tab;
extern volatile LONG g_tab_req_gen[TAB_GEN_SLOTS];
extern volatile LONG g_tab_img_gen[TAB_GEN_SLOTS];
extern volatile LONG g_tab_build_gen[TAB_GEN_SLOTS];
extern volatile LONG g_shutting_down;
extern ToolBtn g_btns[8];
extern int g_nbtns;
extern int g_hover_btn;
extern RECT g_url_rect;
extern RECT g_sec_rect;
extern int g_url_focus;
extern int g_url_drag;
extern int g_find_open;
extern char g_find_q[128];
extern UiEdit g_find_edit;
extern int g_find_hits[MAX_FIND];
extern int g_find_nhits;
extern int g_find_cur;
extern int g_sb_drag, g_sb_drag_y, g_sb_drag_scroll;
extern int g_page_sel_drag;
extern BlhHit g_press_hit;
extern int g_press_tab, g_press_x, g_press_y, g_press_moved;
extern DWORD g_press_tick;
extern int g_hover_x, g_hover_y;
extern double g_hover_next_ms;
extern int g_drag_x, g_drag_y;
extern HDC g_bb_dc;
extern HBITMAP g_bb_bmp, g_bb_old;
extern unsigned int *g_bb_px;
extern int g_bb_w, g_bb_h;
extern unsigned g_dirty;
extern HANDLE g_imgq_ev;
const char *tab_title(const BrowserTab *t);
void update_window_title(void);
void find_recompute(BrowserTab *t);
void scroll_to_run(BrowserTab *t, int run_or_y);
DWORD WINAPI lh_destroy_thread(LPVOID param);
void tab_show_lh(BrowserTab *t, BrowserLH *lh, int adopt_flags);
void start_build(BrowserTab *t, int new_html);
void handle_build_done(BrowserTab *t, BuildTask *bt);
void relayout_tab(BrowserTab *t, int keep_images);
void tab_layout_images(BrowserTab *t);
void tab_image_delivered(BrowserTab *t, int changes_layout);
void start_tab_images(BrowserTab *t);
BrowserTab *tab_create(const char *start_url);
void tab_free_resources(BrowserTab *t);
void tab_close(int idx);
void tab_switch(int idx);

/* browser_fetch.c */
extern int g_js_enabled;
void free_fetch_done_msg(FetchDoneMsg *dm);
void set_tab_html(BrowserTab *t, const char *url, const char *hdrs,
                  const char *html, size_t len, int is_html, int status);
void show_cert_page(BrowserTab *t);
int  browser_check_allow_untrusted(const BrowserTab *t, NavSource src,
                                   char *out_url, size_t url_cap,
                                   char *out_origin, size_t origin_cap);
static inline int browser_is_allow_untrusted_url(const char *url)
{
    return url && bnet_str_iprefix(url, "about:allow-untrusted");
}
void navigate_tab(BrowserTab *t, const char *raw_url, NavSource src, int record_hist,
                  int is_post, const char *post_body, size_t post_len,
                  const char *insecure_origin);
void tab_sync_from_js(BrowserTab *t);
void handle_fetch_done(BrowserTab *t, FetchDoneMsg *dm);

/* browser_paint.c */
extern DocFonts g_fonts;
extern int g_cw, g_ch;
void create_fonts(void);
void bb_free(void);
void paint(HWND hwnd);

/* browser_edit.c */
int hit_run(BrowserTab *t, int mx, int my);
int url_pos_from_x(BrowserTab *t, int mx);
void url_delete_sel(BrowserTab *t);
void paste_into_url(BrowserTab *t);
int copy_page_selection(BrowserTab *t);
void update_page_hover(BrowserTab *t);
void activate_page_hit(BrowserTab *t, const BlhHit *hit);
void submit_form_idx(BrowserTab *t, int form_idx);
void handle_button(int id);

/* browser_dump.c */
extern int g_dump_js;
int dump_page(const char *raw_url, const char *ca_path, unsigned tls_flags);
int run_cert_selftest(int argc, const char **argv);

static inline LONG tab_bump_req_gen(BrowserTab *t)
{
    LONG g = InterlockedIncrement(&g_tab_req_gen[t->id & (TAB_GEN_SLOTS - 1)]);
    t->req_gen = g;
    return g;
}

static inline LONG tab_bump_img_gen(BrowserTab *t)
{
    LONG g = InterlockedIncrement(&g_tab_img_gen[t->id & (TAB_GEN_SLOTS - 1)]);
    t->img_gen = g;
    return g;
}

/* Ends the running build of the tab; its result will be discarded. */
static inline void tab_cancel_build(BrowserTab *t)
{
    t->build_gen = InterlockedIncrement(&g_tab_build_gen[t->id & (TAB_GEN_SLOTS - 1)]);
    t->building = t->build_new_html = t->build_due = 0;
}

static inline BrowserTab *cur_tab(void) { return (g_cur_tab >= 0 && g_cur_tab < g_ntabs) ? g_tabs[g_cur_tab] : NULL; }

static inline BrowserTab *find_tab_by_id(int id)
{
    for (int i = 0; i < g_ntabs; i++)
        if (g_tabs[i]->id == id) return g_tabs[i];
    return NULL;
}

static inline int chrome_top_h(void) { return TOOLBAR_H + (g_ntabs > 1 ? TABBAR_H : 0); }

static inline void mark_dirty(unsigned mask)
{
    g_dirty |= mask;
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

static inline int tab_use_lh(const BrowserTab *t)
{
    return blh_available() && t && t->lh && t->raw_is_html && !t->view_src;
}

static inline void clear_page_selection(BrowserTab *t)
{
    t->sel_active = 0;
    if (t->lh) blh_sel_clear(t->lh);
    mark_dirty(DIRTY_PAGE);
}

static inline int tab_doc_h(const BrowserTab *t)
{
    if (!t) return 0;
    return tab_use_lh(t) ? blh_doc_height(t->lh) : t->doc.doc_h;
}

static inline void url_set_text(BrowserTab *t, const char *s)
{
    scpy(t->url_edit, s ? s : "", sizeof t->url_edit);
    t->url_len = (int)strlen(t->url_edit);
    t->url_cur = t->url_len;
    t->url_sel_a = t->url_sel_b = t->url_cur;
}

static inline void scroll_clamp(BrowserTab *t)
{
    int view_h = g_ch - chrome_top_h() - STATUS_H;
    int max_s = tab_doc_h(t) - view_h;
    if (max_s < 0) max_s = 0;
    if (t->scroll_y < 0) t->scroll_y = 0;
    if (t->scroll_y > max_s) t->scroll_y = max_s;
}

static inline void page_view_size(int *w, int *h)
{
    *w = g_cw - BDOC_SCROLL_W;
    *h = g_ch - chrome_top_h() - STATUS_H;
    if (*w < 120) *w = 120;
    if (*h < 80) *h = 80;
}

static inline void lh_destroy_later(BrowserLH *lh)
{
    if (!lh) return;
    HANDLE h = CreateThread(NULL, BUILD_STACK, lh_destroy_thread, lh, 0, NULL);
    if (h) CloseHandle(h);
    else blh_destroy(lh);
}

static inline void free_build_task(BuildTask *bt)
{
    if (!bt) return;
    lh_destroy_later(bt->lh);
    blh_image_sizes_free(bt->known_images);
    free(bt->html);
    free(bt);
}

/* After a change of the window size, the zoom or the theme. The other tabs follow when they
 * are shown. */
static inline void relayout_all_tabs(void)
{
    for (int i = 0; i < g_ntabs; i++) g_tabs[i]->layout_stale = 1;
    relayout_tab(cur_tab(), 1);
}

/* Pastes into the form field of a litehtml page that has the keyboard. */
static inline void paste_into_ctrl(BrowserTab *t)
{
    char clip[512];
    int n = ui_clip_get(g_hwnd, clip, (int)sizeof clip), dummy = -1;
    for (int i = 0; i < n; i++)
        if ((unsigned char)clip[i] >= 32) blh_ctrl_key(t->lh, t->focus_ctrl, WM_CHAR, (WPARAM)(unsigned char)clip[i], &dummy);
    mark_dirty(DIRTY_PAGE);
}

/* Moves the end of the selection to the point (mx, my) of the window. */
static inline void drag_page_selection(BrowserTab *t, int mx, int my)
{
    blh_sel_extend(t->lh, mx, my - chrome_top_h() + t->scroll_y);
    mark_dirty(DIRTY_PAGE);
}

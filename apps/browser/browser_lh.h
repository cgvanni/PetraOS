/* browser_lh.h - litehtml CSS 2.1 + Flexbox GDI32/DIB container adapter for PetraOS browser. */
#ifndef PETRA_BROWSER_LH_H
#define PETRA_BROWSER_LH_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BrowserLH BrowserLH;

enum {
    BLH_HIT_NONE     = 0,
    BLH_HIT_LINK     = 1,
    BLH_HIT_JS_ELEM  = 2,
    BLH_HIT_INPUT    = 3,
    BLH_HIT_CHECKBOX = 4,
    BLH_HIT_SUBMIT   = 5
};

enum {
    BLH_IMG_PENDING = 0,
    BLH_IMG_LOADING = 1,
    BLH_IMG_READY   = 2,
    BLH_IMG_FAILED  = 3
};

typedef struct BlhHit {
    int  kind;
    char href[1024];
    char elem_id[128];
    char bjs_id[32];
    char onclick[512];
    int  ctrl_idx;
    int  form_idx;
} BlhHit;

typedef struct BlhLoadOpts {
    const char *base_url;
    const char *insecure_origin;
    int         light_theme;   /* 0 = dark Catppuccin default, 1 = light canvas */
    int         zoom;          /* -1, 0, +1 */
    int         viewport_w;
    int         viewport_h;
    const struct BlhImageSizes *known_images;  /* from blh_image_sizes(), or NULL */
    int       (*is_canceled)(void *ctx);       /* nonzero ends the build; or NULL */
    void       *cancel_ctx;
} BlhLoadOpts;

typedef struct BlhCssOpts {
    const char *base_url;
    const char *ca_path;
    unsigned    tls_flags;
    const char *insecure_origin;
    int         light_theme;
    int       (*is_canceled)(void *ctx);   /* called on several threads */
    void       *cancel_ctx;
} BlhCssOpts;

/* Returns 1 if compiled with litehtml support, 0 if stubbed. */
int        blh_available(void);
void       blh_destroy(BrowserLH *lh);

/* Threads: a BrowserLH can be built, used and destroyed on different threads, but only one
 * thread may use it at a time. Functions that take a BrowserLH run on the thread that has it. */

/* Style sheet loading for worker threads. blh_css_scan() starts the download of the
 * <link rel="stylesheet"> and @import files of a page and returns; it can be called again
 * for a later version of the page. blh_css_finish() waits for the downloads (at most 8 s
 * after blh_css_begin()) and releases cl. blh_build() does not access the network: it
 * uses the files loaded this way. */
typedef struct BlhCssLoad BlhCssLoad;
BlhCssLoad *blh_css_begin(const BlhCssOpts *opts);
void        blh_css_scan(BlhCssLoad *cl, const char *html, size_t html_len);
void        blh_css_finish(BlhCssLoad *cl);

/* Sizes of the decoded pictures of a page. A build that gets them lays the same pictures out
 * with their size before blh_adopt() hands over the pixels. */
typedef struct BlhImageSizes BlhImageSizes;
BlhImageSizes *blh_image_sizes(const BrowserLH *lh);
void           blh_image_sizes_free(BlhImageSizes *sizes);

/* Parses HTML and lays it out. Returns NULL if it was canceled or memory ran out. */
BrowserLH *blh_build(const char *html, size_t html_len, const BlhLoadOpts *opts);

/* Moves the decoded pictures of old, which lh replaces, to lh.
 * BLH_ADOPT_SAME_PAGE: both are versions of one page; keeps the selection, and the states of
 * the pictures if both have the same ones.
 * BLH_ADOPT_INPUT: both were built from the same HTML; keeps what was typed into the form fields.
 * Result: BLH_ADOPTED_NEW_SIZES if lh must be laid out again, BLH_ADOPTED_IMAGES if the states
 * of the pictures were kept, so that downloads in progress deliver to lh. */
enum { BLH_ADOPT_SAME_PAGE = 1, BLH_ADOPT_INPUT = 2 };
enum { BLH_ADOPTED_NEW_SIZES = 1, BLH_ADOPTED_IMAGES = 2 };
int blh_adopt(BrowserLH *lh, BrowserLH *old, int flags);

/* 1 if lh was built for another zoom or theme, which only a new build can change. */
int blh_needs_build(const BrowserLH *lh, int zoom, int light_theme);
int blh_view_is(const BrowserLH *lh, int viewport_w, int viewport_h);

/* Lays lh out again, for a new view size or new picture sizes. */
void blh_relayout(BrowserLH *lh, int viewport_w, int viewport_h);

/* Paint visible region of document into 32-bit top-down DIB back-buffer. */
void blh_paint(BrowserLH *lh, HDC dc, unsigned int *bb_px, int bb_w, int bb_h,
               int top_y, int view_h, int scroll_x, int scroll_y,
               int focus_ctrl, const char *find_query, int find_cur_idx);

/* Document metrics & metadata */
int         blh_doc_width(const BrowserLH *lh);
int         blh_doc_height(const BrowserLH *lh);
const char *blh_title(const BrowserLH *lh);
int         blh_find_anchor(const BrowserLH *lh, const char *name);

/* Mouse interaction (doc_x = mx + scroll_x, doc_y = my - top_y + scroll_y).
 * blh_mouse_move returns 1 if visual hover state changed. */
int  blh_mouse_move(BrowserLH *lh, int doc_x, int doc_y, char *hover_url, size_t hover_cap);
void blh_mouse_click(BrowserLH *lh, int doc_x, int doc_y, BlhHit *out_hit);

/* Async image pipeline */
int         blh_image_count(const BrowserLH *lh);
int         blh_image_state(const BrowserLH *lh, int idx);
const char *blh_image_url(const BrowserLH *lh, int idx);
void        blh_image_set_state(BrowserLH *lh, int idx, int state);
/* Takes ownership of px (0xAARRGGBB from bdoc_decode_image_bytes) if px != NULL.
 * Returns 1 if the picture changes the layout: the caller must then call blh_relayout()
 * with the current size, once for any number of pictures. */
int         blh_image_set_pixels(BrowserLH *lh, int idx, unsigned int *px, int w, int h, int alpha);

/* Form controls */
int  blh_ctrl_count(const BrowserLH *lh);
int  blh_ctrl_is_text(const BrowserLH *lh, int ctrl_idx);
/* Handle WM_CHAR / WM_KEYDOWN on focused text/password input.
 * Sets *out_submit_form >= 0 if Enter was pressed to submit a form. Returns 1 if handled. */
int  blh_ctrl_key(BrowserLH *lh, int ctrl_idx, UINT msg, WPARAM wp, int *out_submit_form);
void blh_ctrl_toggle_check(BrowserLH *lh, int ctrl_idx);
int  blh_build_form_submit(const BrowserLH *lh, int form_idx, const char *base_url,
                           char *out_url, size_t url_cap,
                           char *out_post, size_t post_cap, int *out_is_post);

/* Find-in-page & clipboard text extraction */
int   blh_find_matches(BrowserLH *lh, const char *query, int *out_y_list, int max_hits);

/* Text selection. The points are document coordinates; the selection reaches from the point of
 * blh_sel_start() to that of blh_sel_extend(). blh_sel_word() selects the word at a point.
 * blh_sel_text() returns the selected text in Latin-1 (release it with free()), or NULL if
 * nothing is selected. */
void  blh_sel_clear(BrowserLH *lh);
void  blh_sel_start(BrowserLH *lh, int doc_x, int doc_y);
void  blh_sel_extend(BrowserLH *lh, int doc_x, int doc_y);
void  blh_sel_word(BrowserLH *lh, int doc_x, int doc_y);
void  blh_sel_all(BrowserLH *lh);
char *blh_sel_text(BrowserLH *lh, size_t *out_len);

#ifdef __cplusplus
}
#endif
#endif /* PETRA_BROWSER_LH_H */

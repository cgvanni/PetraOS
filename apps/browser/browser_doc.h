/* browser_doc.h - HTML/CSS parser, table & word-wrap layout engine, image
 * decoding, multi-field forms, anchors, and --dump text serializer.
 */
#ifndef PETRA_BROWSER_DOC_H
#define PETRA_BROWSER_DOC_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stddef.h>
#include "browser_net.h"

#define BDOC_PAGE_PAD_X  24
#define BDOC_PAGE_PAD_Y  18
#define BDOC_SCROLL_W    12
#define BDOC_DUMP_COLS   80

enum {
    ST_BODY = 0,
    ST_BOLD,
    ST_ITALIC,
    ST_LINK,
    ST_H1,
    ST_H2,
    ST_H3,
    ST_CODE,
    ST_PRE,
    ST_SMALL,
    ST_HR,
    ST_QUOTE_BAR,
    ST_PRE_BG,
    ST_BOX_BG,
    ST_BOX_BORDER,
    ST_INPUT,
    ST_CHECKBOX,
    ST_SUBMIT,
    ST_IMAGE
};

#define RF_UNDERLINE  0x01u
#define RF_STRIKE     0x02u
#define RF_MARK       0x04u
#define RF_HAS_FG     0x08u
#define RF_HAS_BG     0x10u

typedef struct Run {
    int      x, y, w, h;
    int      style;
    unsigned flags;
    COLORREF fg, bg;
    int      link_idx;      /* index into doc->links, or -1 */
    int      form_idx;      /* index into doc->forms, or -1 */
    int      ctrl_idx;      /* index into doc->ctrls, or -1 */
    int      img_idx;       /* index into doc->imgs, or -1 */
    size_t   text_off;      /* byte offset into doc->arena */
    int      len;
} Run;

typedef struct LinkItem {
    char url[BNET_MAX_URL];
} LinkItem;

typedef struct FormGroup {
    char action[BNET_MAX_URL];
    int  is_post;
} FormGroup;

enum {
    FC_TEXT = 0,
    FC_PASSWORD,
    FC_HIDDEN,
    FC_CHECKBOX,
    FC_SUBMIT
};

typedef struct FormCtrl {
    int  form_idx;
    int  kind;
    char name[128];
    char value[512];
    char placeholder[128];
    int  val_len;
    int  val_cur;
    int  val_scroll;
    int  checked;
} FormCtrl;

enum {
    IMG_PENDING = 0,
    IMG_READY,
    IMG_FAILED
};

typedef struct DocImage {
    char          url[BNET_MAX_URL];
    char          alt[160];
    int           attr_w, attr_h;
    int           state;
    int           w, h, alpha;
    unsigned int *px;       /* 0xAARRGGBB top-down (allocated with VirtualAlloc via img_decode) */
} DocImage;

typedef struct DocAnchor {
    char id[128];
    int  y;
} DocAnchor;

typedef struct DocFonts {
    HFONT body, bold, h1, h2, mono, small_f;
    int   body_h, h1_h, h2_h, mono_h, small_h;
} DocFonts;

typedef struct DocState {
    Run       *runs;
    int        nruns, runs_cap;
    char      *arena;
    size_t     arena_len, arena_cap;
    LinkItem  *links;
    int        nlinks, links_cap;
    FormGroup *forms;
    int        nforms, forms_cap;
    FormCtrl  *ctrls;
    int        nctrls, ctrls_cap;
    DocImage  *imgs;
    int        nimgs, imgs_cap;
    DocAnchor *anchors;
    int        nanchors, anchors_cap;
    int        doc_h;
    char       page_title[256];
    COLORREF   page_bg;
    int        has_page_bg;
} DocState;

/* Font width cache & measurement */
void bdoc_widths_reset(void);
HFONT bdoc_font_for_style(const DocFonts *f, int style);
int  bdoc_line_h_for_style(const DocFonts *f, int style);
int  bdoc_measure_text(HDC dc, HFONT font, const char *s, int len);

/* Document lifecycle */
void bdoc_clear(DocState *doc, int keep_images);
void bdoc_free_images(DocState *doc);
const char *bdoc_run_text(const DocState *doc, const Run *r);
int  bdoc_first_run_at_y(const DocState *doc, int min_y);
int  bdoc_find_anchor(const DocState *doc, const char *frag);

/* Thread-safe image decoder (PNG, JPEG, GIF, BMP, PPM/PGM) -> fills DocImage */
int  bdoc_decode_image_bytes(const unsigned char *data, size_t len, DocImage *out);
void bdoc_free_image_pixels(DocImage *im);
/* Releases the pixels of a decoded image (VirtualAlloc memory, see imgdec.h); NULL is allowed. */
void bdoc_free_pixels(unsigned int *px);

/* HTML/CSS and plain-text layout */
void bdoc_layout_html(DocState *doc, HDC dc, const DocFonts *fonts,
                      const char *base_url, const char *html, size_t len,
                      int view_w, int dump_mode);
void bdoc_layout_plain_text(DocState *doc, HDC dc, const DocFonts *fonts,
                            const char *hdrs, size_t hlen,
                            const char *body, size_t blen,
                            int view_w, int show_headers);

/* Contrast-safe CSS color adaptation for dark or light page canvas */
COLORREF bdoc_adapt_fg(COLORREF fg, COLORREF bg);
COLORREF bdoc_adapt_bg(COLORREF css_bg, COLORREF page_bg, int light_mode);

/* HTML escaping helper */
void bdoc_html_escape(const char *in, char *out, size_t cap);

/* Form submission builder: returns URL in url_out and optional POST body in post_out */
int  bdoc_build_form_submit(const DocState *doc, int form_idx, const char *cur_url,
                            char *url_out, size_t url_cap,
                            char *post_out, size_t post_cap, int *is_post_out);

/* Built-in start page HTML */
const char *bdoc_home_html(size_t *len_out);

#endif /* PETRA_BROWSER_DOC_H */

/* browser_lh.cpp - litehtml CSS 2.1 + Flexbox GDI32/DIB container adapter
 * for the PetraOS browser.
 *
 * PetraOS Win32 constraints respected throughout:
 *  - Never calls SetRect() (unimplemented in PetraOS USER32.dll).
 *  - Never calls AlphaBlend() (stubbed in PetraOS); alpha-blended images and
 *    translucent fills are written directly to the 32-bit top-down BGRX DIB.
 *  - Converts UTF-8 to Latin-1 (with ASCII punctuation fallbacks) before
 *    measuring or drawing text via GetTextExtentPoint32A / TextOutA.
 */
#define _CRT_SECURE_NO_WARNINGS
#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifdef PETRA_HAVE_LITEHTML

extern "C" {
#include "browser_net.h"
#include "browser_doc.h"
#include "browser_font.h"
#include "browser_img.h"
}
#ifdef _MSC_VER
#pragma warning(disable : 4244) /* litehtml v0.10 pixel_t (float) <-> Win32 GDI int */
#endif
#include "browser_lh.h"
#define UI_COLORS_ONLY
#include "ui.h"

#include <litehtml.h>
#include <litehtml/num_cvt.h>
#include <litehtml/render_item.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{

#include "browser_lh_css.inl"
/* ------------------------------------------- process-wide shared FontCache */

struct CachedFont {
    int px;
    bool bold, italic, mono;
    bool is_ttf;
    int ttf_face;
    HFONT hf;
    int height, ascent, descent, x_height;
    bool widths_ok;
    INT char_w[256];
};

static const int kFontCacheCap = 64;
static SRWLOCK g_font_lock = SRWLOCK_INIT;
static CachedFont g_fonts[kFontCacheCap];
static int g_nfonts = 0;
static HDC g_measure_dc = NULL;

static const CachedFont *font_cache_get(int px, bool bold, bool italic, bool mono,
                                        int ttf_face = -1)
{
    if (px < 8) {
        px = 8;
    }

    if (px > 96) {
        px = 96;
    }

    bool use_ttf = bfont_available() != 0;
    if (use_ttf && ttf_face < 0) {
        ttf_face = mono ? (bold ? BFONT_MONO_BOLD : BFONT_MONO_REG)
                        : (bold && italic ? BFONT_SANS_BOLDITALIC
                                          : (bold ? BFONT_SANS_BOLD
                                                  : (italic ? BFONT_SANS_ITALIC : BFONT_SANS_REG)));
    }

    AcquireSRWLockExclusive(&g_font_lock);
    for (int i = 0; i < g_nfonts; i++) {
        if (g_fonts[i].px == px && g_fonts[i].is_ttf == use_ttf &&
            (use_ttf ? (g_fonts[i].ttf_face == ttf_face)
                     : (g_fonts[i].bold == bold && g_fonts[i].italic == italic &&
                        g_fonts[i].mono == mono))) {
            const CachedFont *res = &g_fonts[i];
            ReleaseSRWLockExclusive(&g_font_lock);
            return res;
        }
    }

    if (g_nfonts < kFontCacheCap) {
        if (!g_measure_dc) {
            g_measure_dc = CreateCompatibleDC(NULL);
        }

        CachedFont &cf = g_fonts[g_nfonts];
        std::memset(&cf, 0, sizeof cf);
        cf.px = px;
        cf.bold = bold;
        cf.italic = italic;
        cf.mono = mono;
        cf.is_ttf = use_ttf;
        cf.ttf_face = ttf_face;
        cf.hf = CreateFontA(-px, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, italic ? TRUE : FALSE, FALSE,
                            FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            DEFAULT_QUALITY, (DWORD)(mono ? FIXED_PITCH : VARIABLE_PITCH),
                            mono ? "Consolas" : "Segoe UI");
        cf.height = px + 3;
        cf.ascent = px;
        cf.descent = 3;
        cf.x_height = (px * 2) / 3;

        if (use_ttf) {
            bfont_metrics(ttf_face, px, &cf.height, &cf.ascent, &cf.descent, &cf.x_height);
            for (int c = 32; c < 127; c++) {
                char ch[2] = {(char)c, 0};
                cf.char_w[c] = bfont_measure_utf8(ttf_face, px, ch, 1);
            }
            for (int c = 128; c < 256; c++) {
                /* Latin-1 codepoint encoded as UTF-8 for SelChunk width table */
                char u8[3] = {(char)(0xC0 | (c >> 6)), (char)(0x80 | (c & 0x3F)), 0};
                cf.char_w[c] = bfont_measure_utf8(ttf_face, px, u8, 2);
            }
            cf.widths_ok = true;
        } else if (g_measure_dc && cf.hf) {
            HGDIOBJ old = SelectObject(g_measure_dc, cf.hf);
            TEXTMETRICA tm;

            if (GetTextMetricsA(g_measure_dc, &tm) && tm.tmHeight > 0) {
                cf.height = tm.tmHeight;
                cf.ascent = tm.tmAscent > 0 ? tm.tmAscent : (tm.tmHeight * 4 / 5);
                cf.descent = tm.tmDescent >= 0 ? tm.tmDescent : (cf.height - cf.ascent);
                cf.x_height = (std::max)(1, cf.ascent * 2 / 3);
            }

            cf.widths_ok = GetCharWidth32A(g_measure_dc, 0, 255, cf.char_w) != 0;
            SelectObject(g_measure_dc, old);
        }

        g_nfonts++;
        ReleaseSRWLockExclusive(&g_font_lock);
        return &cf;
    }

    /* Cache full: reuse closest existing font so we stay safely under PetraOS MAX_OBJ=512. */
    int best = 0, best_score = 0x7FFFFFFF;
    for (int i = 0; i < g_nfonts; i++) {
        int score =
            std::abs(g_fonts[i].px - px) * 8 +
            (use_ttf ? (g_fonts[i].ttf_face != ttf_face ? 25 : 0)
                     : ((g_fonts[i].mono != mono ? 40 : 0) + (g_fonts[i].bold != bold ? 20 : 0) +
                        (g_fonts[i].italic != italic ? 10 : 0)));
        if (score < best_score) {
            best_score = score;
            best = i;
        }
    }
    const CachedFont *res = &g_fonts[best];
    ReleaseSRWLockExclusive(&g_font_lock);
    return res;
}

static int font_measure_text_fallback(const CachedFont *cf, const std::string &l1)
{
    if (!cf || !cf->hf || l1.empty()) {
        return (int)l1.size() * 8;
    }

    AcquireSRWLockExclusive(&g_font_lock);

    if (!g_measure_dc) {
        g_measure_dc = CreateCompatibleDC(NULL);
    }

    int w = (int)l1.size() * 8;

    if (g_measure_dc) {
        HGDIOBJ old = SelectObject(g_measure_dc, cf->hf);

        SIZE sz = {0, 0};
        if (GetTextExtentPoint32A(g_measure_dc, l1.c_str(), (int)l1.size(), &sz) && sz.cx > 0) {
            w = (int)sz.cx;
        }

        SelectObject(g_measure_dc, old);
    }

    ReleaseSRWLockExclusive(&g_font_lock);
    return w;
}

/* --------------------------------------------------------- GDI handle cache */

struct GdiCache {
    static const int kBrushCap = 20;
    static const int kPenCap = 10;

    HBRUSH brushes[kBrushCap];
    COLORREF brush_col[kBrushCap];
    int nbrush, next_brush;
    HPEN pens[kPenCap];
    COLORREF pen_col[kPenCap];
    int pen_w[kPenCap];
    int npen, next_pen;

    GdiCache() { std::memset(this, 0, sizeof *this); }
    ~GdiCache() { clear(); }

    void clear()
    {
        for (int i = 0; i < nbrush; i++) {
            if (brushes[i]) {
                DeleteObject(brushes[i]);
            }
        }
        for (int i = 0; i < npen; i++) {
            if (pens[i]) {
                DeleteObject(pens[i]);
            }
        }
        std::memset(this, 0, sizeof *this);
    }

    HBRUSH get_brush(COLORREF col)
    {
        for (int i = 0; i < nbrush; i++) {
            if (brush_col[i] == col) {
                return brushes[i];
            }
        }

        HBRUSH b = CreateSolidBrush(col);
        if (!b) {
            return NULL;
        }

        int idx = (nbrush < kBrushCap) ? nbrush++ : (next_brush++ % kBrushCap);
        if (brushes[idx]) {
            DeleteObject(brushes[idx]);
        }

        brushes[idx] = b;
        brush_col[idx] = col;
        return b;
    }

    HPEN get_pen(COLORREF col, int w)
    {
        if (w < 1) {
            w = 1;
        }

        for (int i = 0; i < npen; i++) {
            if (pen_col[i] == col && pen_w[i] == w) {
                return pens[i];
            }
        }

        HPEN p = CreatePen(PS_SOLID, w, col);
        if (!p) {
            return NULL;
        }

        int idx = (npen < kPenCap) ? npen++ : (next_pen++ % kPenCap);
        if (pens[idx]) {
            DeleteObject(pens[idx]);
        }

        pens[idx] = p;
        pen_col[idx] = col;
        pen_w[idx] = w;
        return p;
    }
};

/* ----------------------------------------------------- data types & structs */

struct PetraFont {
    const CachedFont *cf;
    int underline, linethrough, overline;
};

struct ImgEntry {
    std::string url;
    int w, h, alpha, state;
    bool sizes_layout; /* an element takes its size from the decoded picture */
    unsigned int *px;  /* 0xAARRGGBB, released with bdoc_free_pixels() */
    ImgEntry() : w(0), h(0), alpha(0), state(BLH_IMG_PENDING), sizes_layout(false), px(nullptr) {}
};

static const size_t kMaxImagesPerPage = 64;

/* Thrown by callbacks of the document container to end a build that is not needed any more. */
struct BuildCanceled {
};

enum CtrlKind {
    CTRL_TEXT = 0,
    CTRL_PASSWORD,
    CTRL_HIDDEN,
    CTRL_CHECKBOX,
    CTRL_SUBMIT,
    CTRL_BUTTON,
    CTRL_TEXTAREA,
    CTRL_SELECT
};

struct FormInfo {
    std::string action;
    int is_post;
    litehtml::element::weak_ptr el;
    FormInfo() : is_post(0) {}
};

struct CtrlInfo {
    int form_idx, kind, cursor, anchor, checked;
    bool is_button_tag;
    std::string name, value, placeholder;
    litehtml::element::weak_ptr el;
    CtrlInfo()
        : form_idx(-1), kind(CTRL_TEXT), cursor(0), anchor(0), checked(0), is_button_tag(false)
    {
    }
};

struct FindMatch {
    int y;
    std::vector<litehtml::position> boxes;
};

struct ClipEntry {
    int saved_dc;
    RECT rc;
};

/* Replaced render item for <input>/<textarea>/<select>: uses intrinsic size
 * unless overridden by author CSS width/height, without aspect-ratio locking. */
class PetraCtrlRenderItem : public litehtml::render_item
{
  protected:
    litehtml::rendered_width _render(litehtml::pixel_t x, litehtml::pixel_t y,
                                     const litehtml::containing_block_context &cb,
                                     litehtml::formatting_context *, bool) override
    {
        litehtml::pixel_t parent_width = cb.width;
        litehtml::containing_block_context self_size = calculate_containing_block_context(cb);
        calc_outlines(parent_width);
        m_pos.move_to(x, y);

        litehtml::size sz;
        src_el()->get_content_size(sz, parent_width);

        if (self_size.width.type != litehtml::containing_block_context::cbc_value_type_auto &&
            self_size.width >= 0) {
            m_pos.width = self_size.width;

            if (src_el()->css().get_box_sizing() == litehtml::box_sizing_border_box) {
                m_pos.width = (std::max)(0.0f, m_pos.width - box_sizing_width());
            }
        } else {
            m_pos.width = sz.width;
        }

        if (self_size.height.type != litehtml::containing_block_context::cbc_value_type_auto &&
            self_size.height >= 0) {
            m_pos.height = self_size.height;

            if (src_el()->css().get_box_sizing() == litehtml::box_sizing_border_box) {
                m_pos.height = (std::max)(0.0f, m_pos.height - box_sizing_height());
            }
        } else {
            m_pos.height = sz.height;
        }

        if (!src_el()->css().get_max_width().is_predefined()) {
            litehtml::pixel_t mw = src_el()->get_document()->to_pixels(
                src_el()->css().get_max_width(), src_el()->css().get_font_metrics(), parent_width);

            if (mw > 0 && m_pos.width > mw) {
                m_pos.width = mw;
            }
        }

        if (parent_width > 0 && m_pos.width > parent_width) {
            m_pos.width = parent_width;
        }

        return {width(), width()};
    }

  public:
    explicit PetraCtrlRenderItem(std::shared_ptr<litehtml::element> el)
        : litehtml::render_item(std::move(el))
    {
    }
    std::shared_ptr<litehtml::render_item> clone() override
    {
        return std::make_shared<PetraCtrlRenderItem>(src_el());
    }
};

/* Replaced element subclass for <input>/<textarea>/<select> intrinsic sizing. */
class PetraCtrlElement : public litehtml::html_tag
{
    int m_def_w, m_def_h;

  public:
    PetraCtrlElement(const std::shared_ptr<litehtml::document> &doc, int def_w, int def_h)
        : litehtml::html_tag(doc), m_def_w(def_w), m_def_h(def_h)
    {
    }
    bool is_replaced() const override { return true; }
    void get_content_size(litehtml::size &sz, litehtml::pixel_t) override
    {
        sz.width = (litehtml::pixel_t)m_def_w;
        sz.height = (litehtml::pixel_t)m_def_h;
    }
    std::shared_ptr<litehtml::render_item>
    create_render_item(const std::shared_ptr<litehtml::render_item> &parent_ri) override
    {
        auto ret = std::make_shared<PetraCtrlRenderItem>(shared_from_this());
        ret->parent(parent_ri);
        return ret;
    }
};

/* ----------------------------------------------------- master CSS builder */

static std::string build_master_css(int light_theme)
{
    std::string css(litehtml::master_css);
    css += "\n"
           "[hidden] { display: none !important; }\n"
           "body { margin: 16px 22px; font-family: \"Segoe UI\", sans-serif; "
           "font-size: 15px; line-height: 1.4; }\n"
           "p { margin: 8px 0; }\n"
           "input { display: inline-block; margin: 2px 4px 2px 0; vertical-align: middle; }\n"
           "input[type=\"hidden\"] { display: none; margin: 0; }\n"
           "textarea { display: inline-block; margin: 2px 4px 2px 0; vertical-align: top; }\n"
           "select { display: inline-block; margin: 2px 4px 2px 0; vertical-align: middle; }\n"
           "button { display: inline-block; padding: 3px 10px; margin: 2px 4px 2px 0; "
           "vertical-align: middle; border-radius: 4px; cursor: pointer; }\n"
           "table { border-collapse: collapse; text-align: left; }\n"
           "td, th { padding: 4px 8px; }\n"
           "pre { padding: 8px 10px; border-radius: 4px; }\n"
           "code { padding: 1px 4px; border-radius: 3px; }\n";

    if (light_theme) {
        css += "html, body { background-color: #ffffff; color: #1e2030; }\n"
               "a, a:link { color: #1a5fb4; }\n"
               "pre, code { background-color: #f0f2f6; color: #2e7d32; font-family: Consolas, "
               "monospace; }\n"
               "th { background-color: #f0f2f6; }\n"
               "td, th { border-color: #d0d4de; }\n"
               "blockquote { border-left: 3px solid #acb0be; padding-left: 12px; color: #5c5f77; "
               "margin: 10px 0 10px 8px; }\n"
               "hr { border: 0; border-top: 1px solid #d0d4de; margin: 12px 0; }\n"
               "button { background-color: #eceff4; color: #1e2030; border: 1px solid #bcc0cc; }\n";
    } else {
        css += "html, body { background-color: #1e1e2e; color: #cdd6f4; }\n"
               "a, a:link { color: #89b4fa; }\n"
               "pre, code { background-color: #313244; color: #a6e3a1; font-family: Consolas, "
               "monospace; }\n"
               "th { background-color: #313244; }\n"
               "td, th { border-color: #45475a; }\n"
               "blockquote { border-left: 3px solid #585b70; padding-left: 12px; color: #a6adc8; "
               "margin: 10px 0 10px 8px; }\n"
               "hr { border: 0; border-top: 1px solid #45475a; margin: 12px 0; }\n"
               "button { background-color: #313244; color: #cdd6f4; border: 1px solid #585b70; }\n";
    }

    return css;
}

static const char *build_user_css(void)
{
    /* Prevent html/body height:100% from stretching flex headers to full viewport
     * height in litehtml, and hide template/hidden blocks. Inline <svg> elements
     * are extracted into <img> tags and rasterized via LunaSVG before parsing. */
    return "html, body { height: auto !important; }\n"
           "template { display: none !important; }\n"
           "[hidden] { display: none !important; }\n";
}

class PetraContainer;

/* A word or white space of the page, in document order. */
struct SelChunk {
    std::string text; /* Latin-1, one byte per character */
    std::string
        sep; /* what separates it from the chunk before: line ends, a tab (table cell) or nothing */
    litehtml::position pos;
    const CachedFont *cf;
    bool drawn; /* false: white space at the end of a line */
};

/* A block of the page and the chunks in it, first <= i < last. */
struct SelBlock {
    litehtml::position box;
    size_t first, last;
};

struct SelPos {
    size_t chunk, off;
};

} /* anonymous namespace */

/* Pictures of a page without their pixels (px is NULL). */
struct BlhImageSizes {
    std::vector<ImgEntry> images;
};

/* ------------------------------------------------------------ BrowserLH */

struct BrowserLH {
    std::unique_ptr<PetraContainer> container;
    litehtml::document::ptr doc;

    int ui_font_h;
    GdiCache gdi;
    CssVarMap css_vars;
    CssVarSet css_root_vars;

    std::string base_url, insecure_origin, title, cursor;
    int light_theme, zoom, viewport_w, viewport_h;

    std::vector<ImgEntry> images;
    std::vector<std::string> inline_svgs; /* extracted inline <svg> documents (petra-svg://N) */
    const BlhImageSizes *known_sizes;     /* only during blh_build() */
    int (*is_canceled)(void *ctx);        /* only during blh_build(), or NULL */
    void *cancel_ctx;
    std::vector<FormInfo> forms;
    std::vector<CtrlInfo> ctrls;
    std::string find_query;
    std::vector<FindMatch> find_matches;
    bool find_dirty;

    std::vector<SelChunk> sel_chunks; /* text of the page; valid while !sel_dirty */
    std::vector<SelBlock> sel_blocks; /* blocks with text, an outer one before those in it */
    SelPos sel_a, sel_b;              /* where the selection was started, and its other end */
    bool sel_on, sel_dirty;

    bool in_paint;
    HDC paint_dc;
    unsigned int *bb_px;
    int bb_w, bb_h, paint_top_y, paint_view_h, gdi_save_depth;
    std::vector<ClipEntry> clip_stack;

    BrowserLH()
        : ui_font_h(16), light_theme(1), zoom(0), viewport_w(800), viewport_h(600),
          known_sizes(nullptr), is_canceled(nullptr), cancel_ctx(nullptr), find_dirty(true),
          sel_a(), sel_b(), sel_on(false), sel_dirty(true), in_paint(false), paint_dc(NULL),
          bb_px(nullptr), bb_w(0), bb_h(0), paint_top_y(0), paint_view_h(0), gdi_save_depth(0)
    {
    }

    ~BrowserLH()
    {
        /* Destroy document BEFORE container so delete_font callbacks run safely. */
        doc.reset();
        free_img_vec(images);
        gdi.clear();
    }

    static void free_img_vec(std::vector<ImgEntry> &v)
    {
        for (size_t i = 0; i < v.size(); i++) {
            bdoc_free_pixels(v[i].px);
            v[i].px = nullptr;
        }
        v.clear();
    }

    void check_canceled() const
    {
        if (is_canceled && is_canceled(cancel_ctx)) {
            throw BuildCanceled();
        }
    }

    HFONT get_ui_font()
    {
        int px = zoom < 0 ? 12 : (zoom > 0 ? 17 : 14);
        const CachedFont *cf = font_cache_get(px, false, false, false);
        ui_font_h = cf ? cf->height : (px + 2);
        return cf ? cf->hf : NULL;
    }

    RECT cur_clip() const
    {
        if (!clip_stack.empty()) {
            return clip_stack.back().rc;
        }

        RECT r = {0, 0, bb_w, bb_h};
        return r;
    }

    void dib_fill_rect_alpha(int x0, int y0, int x1, int y1, unsigned char r, unsigned char g,
                             unsigned char b, unsigned char a)
    {
        if (!bb_px || a == 0 || x1 <= x0 || y1 <= y0) {
            return;
        }

        RECT req = {x0, y0, x1, y1}, clp;
        if (!rect_intersect(req, cur_clip(), clp)) {
            return;
        }

        if (clp.left < 0) {
            clp.left = 0;
        }

        if (clp.top < 0) {
            clp.top = 0;
        }

        if (clp.right > bb_w) {
            clp.right = bb_w;
        }

        if (clp.bottom > bb_h) {
            clp.bottom = bb_h;
        }

        if (clp.left >= clp.right || clp.top >= clp.bottom) {
            return;
        }

        if (a == 255) {
            unsigned int solid = ((unsigned int)r << 16) | ((unsigned int)g << 8) | (unsigned int)b;
            for (int y = clp.top; y < clp.bottom; y++) {
                unsigned int *row = bb_px + (size_t)y * (size_t)bb_w;
                for (int x = clp.left; x < clp.right; x++) {
                    row[x] = solid;
                }
            }
            return;
        }

        unsigned int alpha = a, ia = 255u - alpha;
        unsigned int sr = (unsigned int)r * alpha, sg = (unsigned int)g * alpha,
                     sb = (unsigned int)b * alpha;
        for (int y = clp.top; y < clp.bottom; y++) {
            unsigned int *row = bb_px + (size_t)y * (size_t)bb_w;
            for (int x = clp.left; x < clp.right; x++) {
                unsigned int d = row[x];
                unsigned int rr = (sr + ((d >> 16) & 0xFFu) * ia + 127u) / 255u;
                unsigned int gg = (sg + ((d >> 8) & 0xFFu) * ia + 127u) / 255u;
                unsigned int bb = (sb + (d & 0xFFu) * ia + 127u) / 255u;
                row[x] = (rr << 16) | (gg << 8) | bb;
            }
        }
    }

    void dib_blit_image(const ImgEntry &im, int dx, int dy, int dw, int dh, const RECT &extra_clip)
    {
        if (!bb_px || !im.px || im.w <= 0 || im.h <= 0 || dw <= 0 || dh <= 0) {
            return;
        }

        RECT dst_rc = {dx, dy, dx + dw, dy + dh}, c1, clp;
        if (!rect_intersect(dst_rc, cur_clip(), c1) || !rect_intersect(c1, extra_clip, clp)) {
            return;
        }

        if (clp.left < 0) {
            clp.left = 0;
        }

        if (clp.top < 0) {
            clp.top = 0;
        }

        if (clp.right > bb_w) {
            clp.right = bb_w;
        }

        if (clp.bottom > bb_h) {
            clp.bottom = bb_h;
        }

        if (clp.left >= clp.right || clp.top >= clp.bottom) {
            return;
        }

        unsigned int fx =
            (unsigned int)(((uint64_t)(unsigned int)im.w << 16) / (uint64_t)(unsigned int)dw);
        unsigned int fy =
            (unsigned int)(((uint64_t)(unsigned int)im.h << 16) / (uint64_t)(unsigned int)dh);

        for (int y = clp.top; y < clp.bottom; y++) {
            unsigned int sy16 = (unsigned int)(y - dy) * fy;
            int sy0 = (std::min)((int)(sy16 >> 16), im.h - 1);
            int sy1 = (std::min)(sy0 + 1, im.h - 1);
            unsigned int wy = (sy16 >> 8) & 0xFFu;
            const unsigned int *row0 = im.px + (size_t)sy0 * (size_t)im.w;
            const unsigned int *row1 = im.px + (size_t)sy1 * (size_t)im.w;
            unsigned int *dst = bb_px + (size_t)y * (size_t)bb_w;

            for (int x = clp.left; x < clp.right; x++) {
                unsigned int sx16 = (unsigned int)(x - dx) * fx;
                int sx0 = (std::min)((int)(sx16 >> 16), im.w - 1);
                int sx1 = (std::min)(sx0 + 1, im.w - 1);
                unsigned int wx = (sx16 >> 8) & 0xFFu;

                unsigned int p00 = row0[sx0], p10 = row0[sx1], p01 = row1[sx0], p11 = row1[sx1];
                unsigned int w00 = (256u - wx) * (256u - wy), w10 = wx * (256u - wy);
                unsigned int w01 = (256u - wx) * wy, w11 = wx * wy;

                unsigned int a = ((((p00 >> 24) & 0xFFu) * w00 + ((p10 >> 24) & 0xFFu) * w10 +
                                   ((p01 >> 24) & 0xFFu) * w01 + ((p11 >> 24) & 0xFFu) * w11) >>
                                  16);
                unsigned int r = ((((p00 >> 16) & 0xFFu) * w00 + ((p10 >> 16) & 0xFFu) * w10 +
                                   ((p01 >> 16) & 0xFFu) * w01 + ((p11 >> 16) & 0xFFu) * w11) >>
                                  16);
                unsigned int g = ((((p00 >> 8) & 0xFFu) * w00 + ((p10 >> 8) & 0xFFu) * w10 +
                                   ((p01 >> 8) & 0xFFu) * w01 + ((p11 >> 8) & 0xFFu) * w11) >>
                                  16);
                unsigned int b = (((p00 & 0xFFu) * w00 + (p10 & 0xFFu) * w10 + (p01 & 0xFFu) * w01 +
                                   (p11 & 0xFFu) * w11) >>
                                  16);

                if (!im.alpha || a >= 254u) {
                    dst[x] = (r << 16) | (g << 8) | b;
                } else if (a > 0u) {
                    unsigned int d = dst[x], ia = 255u - a;
                    r = (r * a + ((d >> 16) & 0xFFu) * ia + 127u) / 255u;
                    g = (g * a + ((d >> 8) & 0xFFu) * ia + 127u) / 255u;
                    b = (b * a + (d & 0xFFu) * ia + 127u) / 255u;
                    dst[x] = (r << 16) | (g << 8) | b;
                }
            }
        }
    }

    std::string resolve_url(const char *rel, const char *override_base) const
    {
        return resolve_address(
            (override_base && override_base[0]) ? std::string(override_base) : base_url, rel);
    }

    int find_image(const std::string &resolved) const
    {
        for (size_t i = 0; i < images.size(); i++) {
            if (images[i].url == resolved) {
                return (int)i;
            }
        }
        return -1;
    }
};

/* ----------------------------------------------------------- PetraContainer */

namespace
{

#include "browser_lh_container.inl"
#include "browser_lh_select.inl"
} /* anonymous namespace */

/* ------------------------------------------- style sheet loading (worker threads) */

/* Style sheets of one page. Threads take addresses from urls[next..] and end when none is
 * left; a loaded file adds the addresses of its @import rules. lock protects urls, next,
 * running and threads. The result of a load is an entry of the CSS cache. */
struct BlhCssLoad {
    std::string base_url, ca_path, insecure_origin;
    unsigned tls_flags;
    int light_theme;
    int (*is_canceled)(void *ctx);
    void *cancel_ctx;
    double deadline_ms;
    SRWLOCK lock;
    std::vector<std::string> urls;
    size_t next;
    int running;
    std::vector<HANDLE> threads;
};

static int css_load_canceled(void *ctx)
{
    const BlhCssLoad *cl = (const BlhCssLoad *)ctx;
    return bnet_now_ms() > cl->deadline_ms || (cl->is_canceled && cl->is_canceled(cl->cancel_ctx));
}

static DWORD WINAPI css_load_thread(LPVOID param);

static void css_load_add(BlhCssLoad *cl, const std::string &base, const std::string &href)
{
    std::string url = resolve_address(base, href.c_str()), css, css_base;

    if (!bnet_str_iprefix(url.c_str(), "http://") && !bnet_str_iprefix(url.c_str(), "https://")) {
        return;
    }

    if (css_url_is_inactive_theme(url, cl->light_theme) ||
        css_cache_get(url, cl->insecure_origin, css, css_base)) {
        return;
    }

    AcquireSRWLockExclusive(&cl->lock);

    if (cl->urls.size() < kCssMaxFetchesPerPage &&
        std::find(cl->urls.begin(), cl->urls.end(), url) == cl->urls.end()) {
        cl->urls.push_back(std::move(url));

        if (cl->running < kCssThreads) {
            HANDLE h = CreateThread(NULL, 1024 * 1024, css_load_thread, cl, 0, NULL);
            if (h) {
                cl->threads.push_back(h);
                cl->running++;
            }
        }
    }

    ReleaseSRWLockExclusive(&cl->lock);
}

/* Adds the files named by the @import rules of css. */
static void css_load_add_imports(BlhCssLoad *cl, const std::string &base, const std::string &css)
{
    if (css.find("@import") == std::string::npos) {
        return;
    }

    std::string text = css_strip_comments(css);
    for (size_t p = text.find("@import"); p != std::string::npos; p = text.find("@import", p)) {
        p += 7;
        while (p < text.size() && (unsigned char)text[p] <= ' ') {
            p++;
        }

        if (text.compare(p, 4, "url(") == 0) {
            p += 4;
        }

        while (p < text.size() &&
               ((unsigned char)text[p] <= ' ' || text[p] == '"' || text[p] == '\'')) {
            p++;
        }
        size_t e = p;
        while (e < text.size() && (unsigned char)text[e] > ' ' && !std::strchr("\"');", text[e])) {
            e++;
        }

        if (e > p) {
            css_load_add(cl, base, text.substr(p, e - p));
        }
    }
}

static DWORD WINAPI css_load_thread(LPVOID param)
{
    BlhCssLoad *cl = (BlhCssLoad *)param;
    for (;;) {
        std::string url;
        AcquireSRWLockExclusive(&cl->lock);

        if (cl->next < cl->urls.size()) {
            url = cl->urls[cl->next++];
        } else {
            cl->running--;
        }

        ReleaseSRWLockExclusive(&cl->lock);

        if (url.empty()) {
            return 0;
        }

        FetchOpts fo;
        std::memset(&fo, 0, sizeof fo);
        fo.max_body = kCssMaxBytes;
        fo.no_meta_refresh = 1;
        fo.ca_path = cl->ca_path.empty() ? nullptr : cl->ca_path.c_str();
        fo.tls_flags = cl->tls_flags;
        fo.insecure_origin = cl->insecure_origin.empty() ? nullptr : cl->insecure_origin.c_str();
        fo.is_canceled = css_load_canceled;
        fo.cancel_ctx = cl;
        FetchResult *r = bnet_fetch(url.c_str(), &fo);
        try {
            if (r && r->ok && r->http_status < 400 && r->body && r->body_len > 0) {
                std::string css(r->body, r->body_len),
                    base(r->final_url[0] ? r->final_url : url.c_str());
                css_cache_put(url, css, base, cl->insecure_origin);
                css_load_add_imports(cl, base, css);
            }
        } catch (...) {
        } /* out of memory: the page is shown without this file */
        bnet_free_result(r);
    }
}

/* Value of attribute name in the tag html[p..end), with the character references of "&"
 * replaced; empty if the attribute is missing. */
static std::string tag_attr(const char *html, size_t p, size_t end, const char *name)
{
    size_t nl = std::strlen(name);
    while (p < end) {
        while (p < end && ((unsigned char)html[p] <= ' ' || html[p] == '/')) {
            p++;
        }
        size_t k = p;
        while (p < end && (unsigned char)html[p] > ' ' && html[p] != '=' && html[p] != '/') {
            p++;
        }
        bool match = p - k == nl && _strnicmp(html + k, name, nl) == 0;
        while (p < end && (unsigned char)html[p] <= ' ') {
            p++;
        }

        if (p >= end || html[p] != '=') {
            if (p == k) {
                p++;
            }

            continue;
        }

        p++;
        while (p < end && (unsigned char)html[p] <= ' ') {
            p++;
        }
        char q = (p < end && (html[p] == '"' || html[p] == '\'')) ? html[p++] : 0;
        size_t v = p;
        while (p < end && (q ? html[p] != q : (unsigned char)html[p] > ' ')) {
            p++;
        }

        if (match) {
            static const char *const amp[] = {"&amp;", "&#38;", "&#x26;", "&#038;"};
            std::string val(html + v, p - v);
            for (size_t i = val.find('&'); i != std::string::npos; i = val.find('&', i + 1)) {
                for (const char *a : amp) {
                    if (_strnicmp(val.c_str() + i, a, std::strlen(a)) == 0) {
                        val.replace(i, std::strlen(a), "&");
                        break;
                    }
                }
            }
            return val;
        }

        if (q && p < end) {
            p++;
        }
    }
    return std::string();
}

/* End of the tag whose name starts at html[p]: the position of its ">" outside quotes. */
static size_t tag_end(const char *html, size_t p, size_t n)
{
    char q = 0;
    for (; p < n; p++) {
        char c = html[p];

        if (q) {
            if (c == q) {
                q = 0;
            }
        } else if (c == '"' || c == '\'') {
            q = c;
        } else if (c == '>') {
            break;
        }
    }
    return p;
}

static bool tag_is(const char *html, size_t p, size_t n, const char *name)
{
    size_t nl = std::strlen(name);
    return p + nl < n && _strnicmp(html + p, name, nl) == 0 &&
           ((unsigned char)html[p + nl] <= ' ' || html[p + nl] == '>' || html[p + nl] == '/');
}

static void css_load_scan(BlhCssLoad *cl, const char *html, size_t n)
{
    std::string base = cl->base_url;
    for (size_t p = 0; p < n;) {
        const char *lt = (const char *)std::memchr(html + p, '<', n - p);
        if (!lt) {
            break;
        }

        p = (size_t)(lt - html) + 1;
        if (n - p >= 3 && std::memcmp(html + p, "!--", 3) == 0) {
            for (p += 3; p < n && !(html[p] == '>' && html[p - 1] == '-' && html[p - 2] == '-');
                 p++) {
            }
            continue;
        }

        bool is_link = tag_is(html, p, n, "link"), is_base = tag_is(html, p, n, "base");

        bool is_style = tag_is(html, p, n, "style"), is_script = tag_is(html, p, n, "script");
        if (!is_link && !is_base && !is_style && !is_script) {
            continue;
        }

        size_t e = tag_end(html, p, n);

        if (is_link) {
            if (tag_attr(html, p + 4, e, "rel") == "stylesheet") {
                css_load_add(cl, base, tag_attr(html, p + 4, e, "href"));
            }
        } else if (is_base) {
            std::string href = tag_attr(html, p + 4, e, "href");

            if (!href.empty()) {
                base = resolve_address(base, href.c_str());
            }
        } else {
            const char *name = is_style ? "style" : "script";
            size_t close = e;
            while (close < n && !(html[close] == '<' && close + 1 < n && html[close + 1] == '/' &&
                                  tag_is(html, close + 2, n, name))) {
                close++;
            }

            if (is_style && close > e) {
                css_load_add_imports(cl, base, std::string(html + e + 1, close - e - 1));
            }

            e = close;
        }

        p = e;
    }
}

/* ------------------------------------------------------------------ C API */

extern "C" {

BlhCssLoad *blh_css_begin(const BlhCssOpts *opts)
{
    try {
        BlhCssLoad *cl = new BlhCssLoad();
        cl->base_url = opts->base_url ? opts->base_url : "";
        cl->ca_path = opts->ca_path ? opts->ca_path : "";
        cl->insecure_origin = opts->insecure_origin ? opts->insecure_origin : "";
        cl->tls_flags = opts->tls_flags;
        cl->light_theme = opts->light_theme;
        cl->is_canceled = opts->is_canceled;
        cl->cancel_ctx = opts->cancel_ctx;
        cl->deadline_ms = bnet_now_ms() + kCssPageBudgetMs;
        InitializeSRWLock(&cl->lock);
        /* No reallocation under the lock: a failed one would leave it held. */
        cl->urls.reserve(kCssMaxFetchesPerPage);
        cl->threads.reserve(kCssMaxFetchesPerPage);
        return cl;
    } catch (...) {
        return NULL;
    }
}

void blh_css_scan(BlhCssLoad *cl, const char *html, size_t html_len)
{
    if (!cl || !html) {
        return;
    }

    try {
        css_load_scan(cl, html, html_len);
    } catch (...) {
    }
}

void blh_css_finish(BlhCssLoad *cl)
{
    if (!cl) {
        return;
    }

    for (size_t i = 0;; i++) {
        HANDLE h = NULL;
        AcquireSRWLockExclusive(&cl->lock);

        if (i < cl->threads.size()) {
            h = cl->threads[i];
        }

        ReleaseSRWLockExclusive(&cl->lock);

        if (!h) {
            break;
        }

        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
    }
    delete cl;
}

int blh_available(void) { return 1; }

void blh_destroy(BrowserLH *lh)
{
    try {
        delete lh;
    } catch (...) {
    }
}

BlhImageSizes *blh_image_sizes(const BrowserLH *lh)
{
    if (!lh) {
        return NULL;
    }

    try {
        std::unique_ptr<BlhImageSizes> s(new BlhImageSizes());
        for (const ImgEntry &im : lh->images) {
            if (im.state != BLH_IMG_READY) {
                continue;
            }

            s->images.push_back(im);
            s->images.back().px = nullptr;
        }
        return s.release();
    } catch (...) {
        return NULL;
    }
}

void blh_image_sizes_free(BlhImageSizes *sizes) { delete sizes; }

BrowserLH *blh_build(const char *html, size_t html_len, const BlhLoadOpts *opts)
{
    BrowserLH *lh = nullptr;
    try {
        lh = new BrowserLH();
        lh->container.reset(new PetraContainer(lh));
        lh->base_url = opts->base_url ? opts->base_url : "";
        lh->insecure_origin = opts->insecure_origin ? opts->insecure_origin : "";
        lh->light_theme = opts->light_theme;
        lh->zoom = opts->zoom;
        lh->viewport_w = opts->viewport_w > 0 ? opts->viewport_w : 800;
        lh->viewport_h = opts->viewport_h > 0 ? opts->viewport_h : 600;
        lh->is_canceled = opts->is_canceled;
        lh->cancel_ctx = opts->cancel_ctx;
        lh->known_sizes = opts->known_images;
        build_document(lh, std::string(html ? html : "", html ? html_len : 0).c_str());
        lh->is_canceled = nullptr;
        lh->cancel_ctx = nullptr;
        lh->known_sizes = nullptr;
        return lh;
    } catch (...) {
        delete lh;
        return NULL;
    }
}

int blh_adopt(BrowserLH *lh, BrowserLH *old, int flags)
{
    if (!lh || !old) {
        return 0;
    }

    int result = 0;
    try {
        bool same_list = (flags & BLH_ADOPT_SAME_PAGE) && lh->images.size() == old->images.size();
        for (size_t i = 0; same_list && i < lh->images.size(); i++) {
            same_list =
                lh->images[i].url == old->images[i].url && old->images[i].state != BLH_IMG_PENDING;
        }

        for (size_t i = 0; i < old->images.size(); i++) {
            ImgEntry &from = old->images[i];

            int idx = same_list ? (int)i : lh->find_image(from.url);
            if (idx < 0) {
                continue;
            }

            ImgEntry &to = lh->images[(size_t)idx];

            if (to.state == BLH_IMG_READY) {
                continue;
            }

            if (from.state == BLH_IMG_READY && from.px) {
                if (to.sizes_layout && (to.w != from.w || to.h != from.h)) {
                    result |= BLH_ADOPTED_NEW_SIZES;
                }

                to.px = from.px;
                to.w = from.w;
                to.h = from.h;
                to.alpha = from.alpha;
                to.state = BLH_IMG_READY;
                from.px = nullptr;
            } else if (same_list) {
                to.state = from.state;
            }
        }

        if (same_list) {
            result |= BLH_ADOPTED_IMAGES;
        }

        if (flags & BLH_ADOPT_INPUT) {
            size_t n = (std::min)(lh->ctrls.size(), old->ctrls.size());
            for (size_t i = 0; i < n; i++) {
                lh->ctrls[i].value = old->ctrls[i].value;
                lh->ctrls[i].cursor = old->ctrls[i].cursor;
                lh->ctrls[i].anchor = old->ctrls[i].anchor;
                lh->ctrls[i].checked = old->ctrls[i].checked;
            }
        }

        if (flags & BLH_ADOPT_SAME_PAGE) {
            /* sel_update() compares the words with those of the new document. */
            lh->sel_chunks.swap(old->sel_chunks);
            lh->sel_a = old->sel_a;
            lh->sel_b = old->sel_b;
            lh->sel_on = old->sel_on;
            lh->sel_dirty = true;
        }
    } catch (...) {
    }
    return result;
}

int blh_needs_build(const BrowserLH *lh, int zoom, int light_theme)
{
    return lh && (lh->zoom != zoom || lh->light_theme != light_theme);
}

int blh_view_is(const BrowserLH *lh, int viewport_w, int viewport_h)
{
    return lh && lh->viewport_w == viewport_w && lh->viewport_h == viewport_h;
}

void blh_relayout(BrowserLH *lh, int viewport_w, int viewport_h)
{
    if (!lh || !lh->doc) {
        return;
    }

    try {
        if (viewport_w > 0) {
            lh->viewport_w = viewport_w;
        }

        if (viewport_h > 0) {
            lh->viewport_h = viewport_h;
        }

        lh->find_dirty = true;
        lh->sel_dirty = true;
        lh->doc->media_changed();
        lh->doc->render(lh->viewport_w);
    } catch (...) {
    }
}

void blh_paint(BrowserLH *lh, HDC dc, unsigned int *bb_px, int bb_w, int bb_h, int top_y,
               int view_h, int scroll_x, int scroll_y, int focus_ctrl, const char *find_query,
               int find_cur_idx)
{
    if (!lh || !dc || bb_w <= 0 || bb_h <= 0 || view_h <= 0) {
        return;
    }

    int vx0 = 0, vy0 = (std::max)(0, top_y), vx1 = bb_w, vy1 = (std::min)(bb_h, top_y + view_h);
    if (vx1 <= vx0 || vy1 <= vy0) {
        return;
    }

    int base_save = SaveDC(dc);
    IntersectClipRect(dc, vx0, vy0, vx1, vy1);

    try {
        COLORREF vp_bg = lh->light_theme ? RGB(255, 255, 255) : C_BASE;

        if (lh->doc && lh->doc->root()) {
            litehtml::web_color hc = lh->doc->root()->css().get_bg().m_color;

            if (hc.alpha == 255) {
                vp_bg = RGB(hc.red, hc.green, hc.blue);
            }

            auto body_el = lh->doc->root()->select_one("body");
            if (body_el) {
                litehtml::web_color bc = body_el->css().get_bg().m_color;

                COLORREF attr_bg = 0;
                if (parse_html_bgcolor(body_el->get_attr("bgcolor"), attr_bg)) {
                    vp_bg = attr_bg;
                } else if (bc.alpha == 255) {
                    vp_bg = RGB(bc.red, bc.green, bc.blue);
                }
            }
        }

        HBRUSH bg_br = lh->gdi.get_brush(vp_bg);
        if (bg_br) {
            RECT vr = {vx0, vy0, vx1, vy1};
            FillRect(dc, &vr, bg_br);
        }

        if (lh->doc) {
            lh->in_paint = true;
            lh->paint_dc = dc;
            lh->bb_px = bb_px;
            lh->bb_w = bb_w;
            lh->bb_h = bb_h;
            lh->paint_top_y = top_y;
            lh->paint_view_h = view_h;
            lh->gdi_save_depth = 0;
            lh->clip_stack.clear();
            ClipEntry base_ce = {0, {vx0, vy0, vx1, vy1}};
            lh->clip_stack.push_back(base_ce);

            litehtml::position clip_pos(vx0, vy0, vx1 - vx0, vy1 - vy0);
            lh->doc->draw((litehtml::uint_ptr)dc, -scroll_x, top_y - scroll_y, &clip_pos);

            while (lh->clip_stack.size() > 1) {
                ClipEntry ce = lh->clip_stack.back();
                lh->clip_stack.pop_back();

                if (ce.saved_dc) {
                    RestoreDC(dc, ce.saved_dc);
                }
            }
            lh->gdi_save_depth = 0;

            paint_form_controls(lh, dc, top_y, view_h, scroll_x, scroll_y, focus_ctrl, vp_bg);

            sel_paint(lh, -scroll_x, top_y - scroll_y, vy0, vy1);

            if (find_query && find_query[0]) {
                if (lh->find_dirty || lh->find_query != find_query) {
                    recompute_find_matches(lh, find_query);
                }

                for (size_t i = 0; i < lh->find_matches.size(); i++) {
                    bool cur = ((int)i == find_cur_idx);
                    const FindMatch &fm = lh->find_matches[i];
                    for (size_t j = 0; j < fm.boxes.size(); j++) {
                        int bx0 = fm.boxes[j].x - scroll_x, by0 = fm.boxes[j].y + top_y - scroll_y;
                        int bx1 = bx0 + fm.boxes[j].width, by1 = by0 + fm.boxes[j].height;

                        if (by1 <= vy0 || by0 >= vy1) {
                            continue;
                        }

                        lh->dib_fill_rect_alpha(bx0, by0, bx1, by1, cur ? 250 : 249,
                                                cur ? 179 : 226, cur ? 135 : 175, cur ? 160 : 105);
                    }
                }
            }

            lh->clip_stack.clear();
            lh->in_paint = false;
            lh->paint_dc = NULL;
            lh->bb_px = nullptr;
        }
    } catch (...) {
        lh->clip_stack.clear();
        lh->gdi_save_depth = 0;
        lh->in_paint = false;
        lh->paint_dc = NULL;
        lh->bb_px = nullptr;
    }

    if (base_save) {
        RestoreDC(dc, base_save);
    }
}

int blh_doc_width(const BrowserLH *lh)
{
    try {
        return (lh && lh->doc) ? (int)std::ceil(lh->doc->width()) : 0;
    } catch (...) {
        return 0;
    }
}

int blh_doc_height(const BrowserLH *lh)
{
    try {
        return (lh && lh->doc) ? (int)std::ceil(lh->doc->height()) : 0;
    } catch (...) {
        return 0;
    }
}

const char *blh_title(const BrowserLH *lh)
{
    return (lh && !lh->title.empty()) ? lh->title.c_str() : "";
}

int blh_find_anchor(const BrowserLH *lh, const char *name)
{
    if (!lh || !lh->doc || !lh->doc->root() || !name || !name[0]) {
        return -1;
    }

    if (name[0] == '#') {
        name++;
    }

    try {
        return name[0] ? find_anchor_dfs(lh->doc->root(), name, 0) : -1;
    } catch (...) {
        return -1;
    }
}

int blh_mouse_move(BrowserLH *lh, int doc_x, int doc_y, char *hover_url, size_t hover_cap)
{
    if (hover_url && hover_cap > 0) {
        hover_url[0] = 0;
    }

    if (!lh || !lh->doc) {
        return 0;
    }

    try {
        litehtml::position::vector redraw_boxes;
        bool changed = lh->doc->on_mouse_over(doc_x, doc_y, doc_x, doc_y, redraw_boxes);

        litehtml::element::const_ptr cur = lh->doc->get_over_element();
        int hops = 0;
        while (cur && hops++ < 128) {
            const char *tag = cur->get_tagName();
            if (tag && bnet_str_ieq(tag, "a")) {
                const char *href = cur->get_attr("href");
                if (href && href[0]) {
                    if (hover_url && hover_cap > 0) {
                        scpy_safe(hover_url, hover_cap, lh->resolve_url(href, nullptr).c_str());
                    }

                    break;
                }
            }

            cur = cur->parent();
        }
        return changed ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

void blh_mouse_click(BrowserLH *lh, int doc_x, int doc_y, BlhHit *out_hit)
{
    if (!out_hit) {
        return;
    }

    std::memset(out_hit, 0, sizeof *out_hit);
    out_hit->ctrl_idx = -1;
    out_hit->form_idx = -1;

    if (!lh || !lh->doc) {
        return;
    }

    try {
        /* 1. Interactive form controls */
        for (size_t i = 0; i < lh->ctrls.size(); i++) {
            const CtrlInfo &c = lh->ctrls[i];

            if (c.kind == CTRL_HIDDEN) {
                continue;
            }

            auto el = c.el.lock();
            if (!el || ctrl_is_visually_hidden(el, c.kind)) {
                continue;
            }

            litehtml::position p = el->get_placement();

            if (p.width > 1 && p.height > 1 && p.is_point_inside(doc_x, doc_y)) {
                if (const char *eid = el->get_attr("id")) {
                    scpy_safe(out_hit->elem_id, sizeof out_hit->elem_id, eid);
                }

                if (const char *bid = el->get_attr("data-bjs-id")) {
                    scpy_safe(out_hit->bjs_id, sizeof out_hit->bjs_id, bid);
                }

                if (const char *onc = el->get_attr("onclick")) {
                    scpy_safe(out_hit->onclick, sizeof out_hit->onclick, onc);
                }

                out_hit->ctrl_idx = (int)i;
                out_hit->form_idx = c.form_idx;

                if (c.kind == CTRL_TEXT || c.kind == CTRL_PASSWORD || c.kind == CTRL_TEXTAREA ||
                    c.kind == CTRL_SELECT) {
                    out_hit->kind = BLH_HIT_INPUT;
                    return;
                }

                if (c.kind == CTRL_CHECKBOX) {
                    out_hit->kind = BLH_HIT_CHECKBOX;
                    return;
                }

                if (out_hit->bjs_id[0] || out_hit->onclick[0]) {
                    out_hit->kind = BLH_HIT_JS_ELEM;
                    return;
                }

                if (c.kind == CTRL_SUBMIT && c.form_idx >= 0) {
                    out_hit->kind = BLH_HIT_SUBMIT;
                    return;
                }

                return;
            }
        }

        /* 2. DOM hit element & ancestors */
        litehtml::position::vector redraw_boxes;
        lh->doc->on_mouse_over(doc_x, doc_y, doc_x, doc_y, redraw_boxes);
        litehtml::element::const_ptr cur = lh->doc->get_over_element(), js_el, link_el;
        std::string resolved_href;

        int hops = 0;
        while (cur && hops++ < 128) {
            const char *tag = cur->get_tagName();
            const char *bid = cur->get_attr("data-bjs-id"), *onc = cur->get_attr("onclick");

            if (!link_el && tag && bnet_str_ieq(tag, "a")) {
                const char *href = cur->get_attr("href");
                if (href && href[0]) {
                    link_el = cur;
                    resolved_href = lh->resolve_url(href, nullptr);
                }
            }

            if (!js_el && ((bid && bid[0]) || (onc && onc[0]))) {
                js_el = cur;
            }

            cur = cur->parent();
        }

        if (js_el) {
            out_hit->kind = BLH_HIT_JS_ELEM;

            if (const char *eid = js_el->get_attr("id")) {
                scpy_safe(out_hit->elem_id, sizeof out_hit->elem_id, eid);
            }

            if (const char *bid = js_el->get_attr("data-bjs-id")) {
                scpy_safe(out_hit->bjs_id, sizeof out_hit->bjs_id, bid);
            }

            if (const char *onc = js_el->get_attr("onclick")) {
                scpy_safe(out_hit->onclick, sizeof out_hit->onclick, onc);
            }

            if (!resolved_href.empty()) {
                scpy_safe(out_hit->href, sizeof out_hit->href, resolved_href.c_str());
            }

            return;
        }

        if (link_el && !resolved_href.empty()) {
            out_hit->kind = BLH_HIT_LINK;
            scpy_safe(out_hit->href, sizeof out_hit->href, resolved_href.c_str());

            if (const char *eid = link_el->get_attr("id")) {
                scpy_safe(out_hit->elem_id, sizeof out_hit->elem_id, eid);
            }
        }
    } catch (...) {
    }
}

int blh_image_count(const BrowserLH *lh) { return lh ? (int)lh->images.size() : 0; }

int blh_image_state(const BrowserLH *lh, int idx)
{
    return (lh && idx >= 0 && (size_t)idx < lh->images.size()) ? lh->images[(size_t)idx].state
                                                               : BLH_IMG_FAILED;
}

const char *blh_image_url(const BrowserLH *lh, int idx)
{
    return (lh && idx >= 0 && (size_t)idx < lh->images.size()) ? lh->images[(size_t)idx].url.c_str()
                                                               : "";
}

void blh_image_set_state(BrowserLH *lh, int idx, int state)
{
    if (!lh || idx < 0 || (size_t)idx >= lh->images.size()) {
        return;
    }

    ImgEntry &im = lh->images[(size_t)idx];
    im.state = state;

    if (state == BLH_IMG_FAILED) {
        im.w = im.h = 0;
    }
}

int blh_image_set_pixels(BrowserLH *lh, int idx, unsigned int *px, int w, int h, int alpha)
{
    if (!lh || idx < 0 || (size_t)idx >= lh->images.size()) {
        bdoc_free_pixels(px);
        return 0;
    }

    ImgEntry &im = lh->images[(size_t)idx];
    bool new_size = im.w != w || im.h != h;
    bdoc_free_pixels(im.px);

    if (px && w > 0 && h > 0) {
        im.px = px;
        im.w = w;
        im.h = h;
        im.alpha = alpha;
        im.state = BLH_IMG_READY;
    } else {
        bdoc_free_pixels(px);
        im.px = nullptr;
        im.w = im.h = im.alpha = 0;
        im.state = BLH_IMG_FAILED;
    }

    return im.sizes_layout && im.px && new_size ? 1 : 0;
}

int blh_ctrl_count(const BrowserLH *lh) { return lh ? (int)lh->ctrls.size() : 0; }

int blh_ctrl_is_text(const BrowserLH *lh, int ctrl_idx)
{
    if (!lh || ctrl_idx < 0 || (size_t)ctrl_idx >= lh->ctrls.size()) {
        return 0;
    }

    int k = lh->ctrls[(size_t)ctrl_idx].kind;
    return (k == CTRL_TEXT || k == CTRL_PASSWORD || k == CTRL_TEXTAREA) ? 1 : 0;
}

static bool ctrl_word_ch(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '_';
}

static int ctrl_word_left(const std::string &s, int pos)
{
    if (pos <= 0) {
        return 0;
    }

    pos--;
    while (pos > 0 && s[(size_t)pos] == ' ') {
        pos--;
    }

    if (ctrl_word_ch(s[(size_t)pos])) {
        while (pos > 0 && ctrl_word_ch(s[(size_t)(pos - 1)])) {
            pos--;
        }
    } else {
        while (pos > 0 && !ctrl_word_ch(s[(size_t)(pos - 1)]) && s[(size_t)(pos - 1)] != ' ') {
            pos--;
        }
    }

    return pos;
}

static int ctrl_word_right(const std::string &s, int pos)
{
    int len = (int)s.size();
    if (pos >= len) {
        return len;
    }

    if (ctrl_word_ch(s[(size_t)pos])) {
        while (pos < len && ctrl_word_ch(s[(size_t)pos])) {
            pos++;
        }
    } else if (s[(size_t)pos] != ' ') {
        while (pos < len && !ctrl_word_ch(s[(size_t)pos]) && s[(size_t)pos] != ' ') {
            pos++;
        }
    }

    while (pos < len && s[(size_t)pos] == ' ') {
        pos++;
    }
    return pos;
}

static void ctrl_clip_set(const std::string &s)
{
    if (s.empty() || !OpenClipboard(NULL)) {
        return;
    }

    EmptyClipboard();

    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, s.size() + 1);
    if (h) {
        char *p = (char *)GlobalLock(h);
        if (p) {
            memcpy(p, s.c_str(), s.size() + 1);
            GlobalUnlock(h);
        }

        if (!SetClipboardData(CF_TEXT, h)) {
            GlobalFree(h);
        }
    }

    CloseClipboard();
}

int blh_ctrl_key(BrowserLH *lh, int ctrl_idx, UINT msg, WPARAM wp, int *out_submit_form)
{
    if (out_submit_form) {
        *out_submit_form = -1;
    }

    if (!lh || !blh_ctrl_is_text(lh, ctrl_idx)) {
        return 0;
    }

    CtrlInfo &c = lh->ctrls[(size_t)ctrl_idx];
    int n = (int)c.value.size();
    c.cursor = (std::max)(0, (std::min)(c.cursor, n));
    c.anchor = (std::max)(0, (std::min)(c.anchor, n));
    int lo = (std::min)(c.cursor, c.anchor), hi = (std::max)(c.cursor, c.anchor);

    if (msg == WM_KEYDOWN) {
        int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

        if (ctrl && wp == 'A') {
            c.anchor = 0;
            c.cursor = n;
            return 1;
        }

        if ((ctrl && (wp == 'C' || wp == 'X')) || (shift && wp == VK_DELETE)) {
            if (hi > lo && c.kind != CTRL_PASSWORD) {
                ctrl_clip_set(c.value.substr((size_t)lo, (size_t)(hi - lo)));
            }

            if ((wp == 'X' || wp == VK_DELETE) && hi > lo) {
                c.value.erase((size_t)lo, (size_t)(hi - lo));
                c.cursor = c.anchor = lo;
            }

            return 1;
        }

        switch (wp) {
        case VK_LEFT:
            if (!shift && !ctrl && hi > lo) {
                c.cursor = c.anchor = lo;
            } else {
                c.cursor =
                    ctrl ? ctrl_word_left(c.value, c.cursor) : (c.cursor > 0 ? c.cursor - 1 : 0);

                if (!shift) {
                    c.anchor = c.cursor;
                }
            }

            return 1;
        case VK_RIGHT:
            if (!shift && !ctrl && hi > lo) {
                c.cursor = c.anchor = hi;
            } else {
                c.cursor =
                    ctrl ? ctrl_word_right(c.value, c.cursor) : (c.cursor < n ? c.cursor + 1 : n);

                if (!shift) {
                    c.anchor = c.cursor;
                }
            }

            return 1;
        case VK_HOME:
            c.cursor = 0;

            if (!shift) {
                c.anchor = 0;
            }

            return 1;
        case VK_END:
            c.cursor = n;

            if (!shift) {
                c.anchor = n;
            }

            return 1;
        case VK_BACK:
            if (hi > lo) {
                c.value.erase((size_t)lo, (size_t)(hi - lo));
                c.cursor = c.anchor = lo;
            } else if (c.cursor > 0) {
                int target = ctrl ? ctrl_word_left(c.value, c.cursor) : (c.cursor - 1);
                c.value.erase((size_t)target, (size_t)(c.cursor - target));
                c.cursor = c.anchor = target;
            }

            return 1;
        case VK_DELETE:
            if (hi > lo) {
                c.value.erase((size_t)lo, (size_t)(hi - lo));
                c.cursor = c.anchor = lo;
            } else if (c.cursor < n) {
                int target = ctrl ? ctrl_word_right(c.value, c.cursor) : (c.cursor + 1);
                c.value.erase((size_t)c.cursor, (size_t)(target - c.cursor));
                c.anchor = c.cursor;
            }

            return 1;
        case VK_RETURN:
            if (c.kind != CTRL_TEXTAREA && c.form_idx >= 0 && out_submit_form) {
                *out_submit_form = c.form_idx;
            }

            return 1;
        default: return 0;
        }
    }

    if (msg == WM_CHAR) {
        unsigned ch = (unsigned)wp;
        if (ch < 32u || ch == 127u || ch > 255u) {
            return 0;
        }

        if (hi > lo) {
            c.value.erase((size_t)lo, (size_t)(hi - lo));
            c.cursor = c.anchor = lo;
        }

        if (c.value.size() < 4096) {
            c.value.insert((size_t)c.cursor, 1, (char)ch);
            c.cursor++;
            c.anchor = c.cursor;
        }

        return 1;
    }

    return 0;
}

void blh_ctrl_toggle_check(BrowserLH *lh, int ctrl_idx)
{
    if (!lh || ctrl_idx < 0 || (size_t)ctrl_idx >= lh->ctrls.size()) {
        return;
    }

    if (lh->ctrls[(size_t)ctrl_idx].kind == CTRL_CHECKBOX) {
        lh->ctrls[(size_t)ctrl_idx].checked = lh->ctrls[(size_t)ctrl_idx].checked ? 0 : 1;
    }
}

int blh_build_form_submit(const BrowserLH *lh, int form_idx, const char *base_url, char *out_url,
                          size_t url_cap, char *out_post, size_t post_cap, int *out_is_post)
{
    if (out_url && url_cap > 0) {
        out_url[0] = 0;
    }

    if (out_post && post_cap > 0) {
        out_post[0] = 0;
    }

    if (out_is_post) {
        *out_is_post = 0;
    }

    if (!lh || form_idx < 0 || (size_t)form_idx >= lh->forms.size()) {
        return 0;
    }

    const FormInfo &fg = lh->forms[(size_t)form_idx];
    std::string payload;
    for (size_t i = 0; i < lh->ctrls.size(); i++) {
        const CtrlInfo &c = lh->ctrls[i];

        if (c.form_idx != form_idx || c.kind == CTRL_SUBMIT || c.kind == CTRL_BUTTON) {
            continue;
        }

        if (c.kind == CTRL_CHECKBOX && !c.checked) {
            continue;
        }

        if (c.name.empty()) {
            continue;
        }

        const char *vs = (c.kind == CTRL_CHECKBOX && c.value.empty()) ? "on" : c.value.c_str();
        char en[256], ev[1024];
        bnet_url_encode(c.name.c_str(), en, sizeof en);
        bnet_url_encode(vs, ev, sizeof ev);

        if (!payload.empty()) {
            payload.push_back('&');
        }

        payload += en;
        payload.push_back('=');
        payload += ev;
    }

    const char *eff_base = (base_url && base_url[0]) ? base_url : lh->base_url.c_str();
    char resolved[BNET_MAX_URL], base_act[BNET_MAX_URL];

    if (!fg.action.empty()) {
        bnet_resolve_rel_url(eff_base, fg.action.c_str(), resolved, sizeof resolved);
    } else {
        scpy_safe(resolved, sizeof resolved, eff_base);
    }

    bnet_split_fragment(resolved, base_act, sizeof base_act, NULL, 0);

    if (fg.is_post) {
        scpy_safe(out_url, url_cap, base_act);
        scpy_safe(out_post, post_cap, payload.c_str());

        if (out_is_post) {
            *out_is_post = 1;
        }
    } else {
        if (char *q = std::strchr(base_act, '?')) {
            *q = 0;
        }

        std::string full =
            payload.empty() ? std::string(base_act) : (std::string(base_act) + "?" + payload);
        scpy_safe(out_url, url_cap, full.c_str());

        if (out_is_post) {
            *out_is_post = 0;
        }
    }

    return 1;
}

int blh_find_matches(BrowserLH *lh, const char *query, int *out_y_list, int max_hits)
{
    if (!lh) {
        return 0;
    }

    try {
        recompute_find_matches(lh, query);
        int total = (int)lh->find_matches.size();

        if (!out_y_list || max_hits <= 0) {
            return total;
        }

        int n = (std::min)(total, max_hits);
        for (int i = 0; i < n; i++) {
            out_y_list[i] = lh->find_matches[(size_t)i].y;
        }
        return n;
    } catch (...) {
        return 0;
    }
}

void blh_sel_clear(BrowserLH *lh)
{
    if (lh) {
        lh->sel_on = false;
    }
}

void blh_sel_start(BrowserLH *lh, int doc_x, int doc_y)
{
    if (!lh || !lh->doc) {
        return;
    }

    try {
        lh->sel_on = false;

        if (sel_hit(lh, doc_x, doc_y, lh->sel_a) < 0) {
            return;
        }

        lh->sel_b = lh->sel_a;
        lh->sel_on = true;
    } catch (...) {
    }
}

void blh_sel_extend(BrowserLH *lh, int doc_x, int doc_y)
{
    if (!lh || !lh->doc || !lh->sel_on) {
        return;
    }

    try {
        SelPos p;

        if (sel_hit(lh, doc_x, doc_y, p) >= 0 && lh->sel_on) {
            lh->sel_b = p;
        }
    } catch (...) {
    }
}

void blh_sel_word(BrowserLH *lh, int doc_x, int doc_y)
{
    if (!lh || !lh->doc) {
        return;
    }

    try {
        lh->sel_on = false;
        SelPos p;

        if (sel_hit(lh, doc_x, doc_y, p) <= 0) {
            return;
        }

        const SelChunk &c = lh->sel_chunks[p.chunk];

        size_t a = p.off;
        if (a > 0 && (a == c.text.size() || sel_chunk_x(c, a) > doc_x - c.pos.x)) {
            a--; /* the character under the point */
        }

        bool w = sel_is_word(c.text[a]);
        size_t b = a + 1;
        while (a > 0 && sel_is_word(c.text[a - 1]) == w) {
            a--;
        }
        while (b < c.text.size() && sel_is_word(c.text[b]) == w) {
            b++;
        }
        lh->sel_a.chunk = lh->sel_b.chunk = p.chunk;
        lh->sel_a.off = a;
        lh->sel_b.off = b;
        lh->sel_on = true;
    } catch (...) {
    }
}

void blh_sel_all(BrowserLH *lh)
{
    if (!lh || !lh->doc) {
        return;
    }

    try {
        sel_update(lh);

        if (lh->sel_chunks.empty()) {
            return;
        }

        lh->sel_a.chunk = 0;
        lh->sel_a.off = 0;
        lh->sel_b.chunk = lh->sel_chunks.size() - 1;
        lh->sel_b.off = lh->sel_chunks.back().text.size();
        lh->sel_on = true;
    } catch (...) {
    }
}

char *blh_sel_text(BrowserLH *lh, size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }

    if (!lh) {
        return NULL;
    }

    try {
        SelPos lo, hi;
        sel_update(lh);

        if (!sel_bounds(lh, lo, hi)) {
            return NULL;
        }

        std::string out;
        for (size_t i = lo.chunk; i <= hi.chunk; i++) {
            const SelChunk &c = lh->sel_chunks[i];

            if (i > lo.chunk && !c.sep.empty()) {
                while (!out.empty() && out.back() == ' ') {
                    out.pop_back();
                }
                out += c.sep;
            }

            size_t a = i == lo.chunk ? lo.off : 0, b = i == hi.chunk ? hi.off : c.text.size();
            out.append(c.text, a, b - a);
        }

        char *buf = (char *)std::malloc(out.size() + 1);
        if (!buf) {
            return NULL;
        }

        std::memcpy(buf, out.c_str(), out.size() + 1);

        if (out_len) {
            *out_len = out.size();
        }

        return buf;
    } catch (...) {
        return NULL;
    }
}

} /* extern "C" */

#else /* !PETRA_HAVE_LITEHTML */

extern "C" {
#include "browser_doc.h"
}
#ifdef _MSC_VER
#pragma warning(disable : 4244) /* litehtml v0.10 pixel_t (float) <-> Win32 GDI int */
#endif
#include "browser_lh.h"
#include <cstdlib>
#include <cstring>

extern "C" {

int blh_available(void) { return 0; }
BlhCssLoad *blh_css_begin(const BlhCssOpts *o)
{
    (void)o;
    return NULL;
}
void blh_css_scan(BlhCssLoad *c, const char *h, size_t n)
{
    (void)c;
    (void)h;
    (void)n;
}
void blh_css_finish(BlhCssLoad *c) { (void)c; }
void blh_destroy(BrowserLH *lh) { (void)lh; }
BlhImageSizes *blh_image_sizes(const BrowserLH *lh)
{
    (void)lh;
    return NULL;
}
void blh_image_sizes_free(BlhImageSizes *s) { (void)s; }
BrowserLH *blh_build(const char *h, size_t n, const BlhLoadOpts *o)
{
    (void)h;
    (void)n;
    (void)o;
    return NULL;
}
int blh_adopt(BrowserLH *lh, BrowserLH *old, int f)
{
    (void)lh;
    (void)old;
    (void)f;
    return 0;
}
int blh_needs_build(const BrowserLH *lh, int z, int lt)
{
    (void)lh;
    (void)z;
    (void)lt;
    return 0;
}
int blh_view_is(const BrowserLH *lh, int w, int h)
{
    (void)lh;
    (void)w;
    (void)h;
    return 1;
}
void blh_relayout(BrowserLH *lh, int w, int h)
{
    (void)lh;
    (void)w;
    (void)h;
}
void blh_paint(BrowserLH *lh, HDC dc, unsigned int *px, int w, int h, int ty, int vh, int sx,
               int sy, int fc, const char *fq, int fi)
{
    (void)lh;
    (void)dc;
    (void)px;
    (void)w;
    (void)h;
    (void)ty;
    (void)vh;
    (void)sx;
    (void)sy;
    (void)fc;
    (void)fq;
    (void)fi;
}
int blh_doc_width(const BrowserLH *lh)
{
    (void)lh;
    return 0;
}
int blh_doc_height(const BrowserLH *lh)
{
    (void)lh;
    return 0;
}
const char *blh_title(const BrowserLH *lh)
{
    (void)lh;
    return "";
}
int blh_find_anchor(const BrowserLH *lh, const char *name)
{
    (void)lh;
    (void)name;
    return -1;
}
int blh_mouse_move(BrowserLH *lh, int x, int y, char *u, size_t c)
{
    (void)lh;
    (void)x;
    (void)y;

    if (u && c) {
        u[0] = 0;
    }

    return 0;
}
void blh_mouse_click(BrowserLH *lh, int x, int y, BlhHit *h)
{
    (void)lh;
    (void)x;
    (void)y;

    if (h) {
        std::memset(h, 0, sizeof *h);
        h->ctrl_idx = -1;
        h->form_idx = -1;
    }
}
int blh_image_count(const BrowserLH *lh)
{
    (void)lh;
    return 0;
}
int blh_image_state(const BrowserLH *lh, int i)
{
    (void)lh;
    (void)i;
    return BLH_IMG_FAILED;
}
const char *blh_image_url(const BrowserLH *lh, int i)
{
    (void)lh;
    (void)i;
    return "";
}
void blh_image_set_state(BrowserLH *lh, int i, int s)
{
    (void)lh;
    (void)i;
    (void)s;
}
int blh_image_set_pixels(BrowserLH *lh, int i, unsigned int *px, int w, int h, int a)
{
    (void)lh;
    (void)i;
    (void)w;
    (void)h;
    (void)a;
    bdoc_free_pixels(px);
    return 0;
}
int blh_ctrl_count(const BrowserLH *lh)
{
    (void)lh;
    return 0;
}
int blh_ctrl_is_text(const BrowserLH *lh, int i)
{
    (void)lh;
    (void)i;
    return 0;
}
int blh_ctrl_key(BrowserLH *lh, int i, UINT m, WPARAM w, int *sf)
{
    (void)lh;
    (void)i;
    (void)m;
    (void)w;

    if (sf) {
        *sf = -1;
    }

    return 0;
}
void blh_ctrl_toggle_check(BrowserLH *lh, int i)
{
    (void)lh;
    (void)i;
}
int blh_build_form_submit(const BrowserLH *lh, int f, const char *b, char *u, size_t uc, char *p,
                          size_t pc, int *ip)
{
    (void)lh;
    (void)f;
    (void)b;

    if (u && uc) {
        u[0] = 0;
    }

    if (p && pc) {
        p[0] = 0;
    }

    if (ip) {
        *ip = 0;
    }

    return 0;
}
int blh_find_matches(BrowserLH *lh, const char *q, int *y, int m)
{
    (void)lh;
    (void)q;
    (void)y;
    (void)m;
    return 0;
}
void blh_sel_clear(BrowserLH *lh) { (void)lh; }
void blh_sel_start(BrowserLH *lh, int x, int y)
{
    (void)lh;
    (void)x;
    (void)y;
}
void blh_sel_extend(BrowserLH *lh, int x, int y)
{
    (void)lh;
    (void)x;
    (void)y;
}
void blh_sel_word(BrowserLH *lh, int x, int y)
{
    (void)lh;
    (void)x;
    (void)y;
}
void blh_sel_all(BrowserLH *lh) { (void)lh; }
char *blh_sel_text(BrowserLH *lh, size_t *n)
{
    (void)lh;

    if (n) {
        *n = 0;
    }

    return NULL;
}

} /* extern "C" */

#endif /* PETRA_HAVE_LITEHTML */

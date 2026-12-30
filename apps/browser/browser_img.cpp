/* browser_img.cpp - WebP (libwebp) and SVG (LunaSVG) image decoding bridge. */
#define _CRT_SECURE_NO_WARNINGS
#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "browser_img.h"
#include "browser_font.h"

#include <cmath>
#include <cstdint>
#include <cstring>

#ifdef PETRA_HAVE_WEBP
#include "webp/decode.h"
#endif

#ifdef PETRA_HAVE_LUNASVG
#include <lunasvg.h>
#endif

namespace
{

static SRWLOCK g_svg_init_lock = SRWLOCK_INIT;
static int g_svg_inited = 0;

static bool ci_prefix(const unsigned char *p, size_t rem, const char *lit)
{
    size_t n = std::strlen(lit);
    if (rem < n) {
        return false;
    }

    for (size_t i = 0; i < n; i++) {
        unsigned char a = p[i], b = (unsigned char)lit[i];
        if (a >= 'A' && a <= 'Z') {
            a = (unsigned char)(a + 32);
        }

        if (b >= 'A' && b <= 'Z') {
            b = (unsigned char)(b + 32);
        }

        if (a != b) {
            return false;
        }
    }
    return true;
}

static bool ci_find_svg_tag(const unsigned char *data, size_t len)
{
    size_t lim = len < 2048 ? len : 2048;
    for (size_t i = 0; i + 4 <= lim; i++) {
        if (data[i] == '<' && ci_prefix(data + i, lim - i, "<svg")) {
            unsigned char nxt = (i + 4 < lim) ? data[i + 4] : ' ';
            if (nxt == '>' || nxt == ' ' || nxt == '\t' || nxt == '\r' || nxt == '\n' ||
                nxt == '/') {
                return true;
            }
        }
    }
    return false;
}

} /* anonymous namespace */

extern "C" {

void bimg_init(void)
{
#ifdef PETRA_HAVE_LUNASVG
    AcquireSRWLockExclusive(&g_svg_init_lock);

    if (!g_svg_inited) {
        g_svg_inited = 1;
        bfont_init();
        const char *sr = bfont_path(BFONT_SANS_REG);
        const char *sb = bfont_path(BFONT_SANS_BOLD);
        const char *si = bfont_path(BFONT_SANS_ITALIC);
        const char *sbi = bfont_path(BFONT_SANS_BOLDITALIC);
        const char *rr = bfont_path(BFONT_SERIF_REG);
        const char *rb = bfont_path(BFONT_SERIF_BOLD);
        const char *mr = bfont_path(BFONT_MONO_REG);
        const char *mb = bfont_path(BFONT_MONO_BOLD);

        if (sr) {
            lunasvg_add_font_face_from_file("", false, false, sr);
            lunasvg_add_font_face_from_file("sans-serif", false, false, sr);
        }

        if (sb) {
            lunasvg_add_font_face_from_file("", true, false, sb);
            lunasvg_add_font_face_from_file("sans-serif", true, false, sb);
        }

        if (si) {
            lunasvg_add_font_face_from_file("sans-serif", false, true, si);
        }

        if (sbi) {
            lunasvg_add_font_face_from_file("sans-serif", true, true, sbi);
        }

        if (rr) {
            lunasvg_add_font_face_from_file("serif", false, false, rr);
        }

        if (rb) {
            lunasvg_add_font_face_from_file("serif", true, false, rb);
        }

        if (mr) {
            lunasvg_add_font_face_from_file("monospace", false, false, mr);
        }

        if (mb) {
            lunasvg_add_font_face_from_file("monospace", true, false, mb);
        }
    }

    ReleaseSRWLockExclusive(&g_svg_init_lock);
#endif
}

int bimg_is_webp_bytes(const unsigned char *data, size_t len)
{
    return data && len >= 12 && data[0] == 'R' && data[1] == 'I' && data[2] == 'F' &&
           data[3] == 'F' && data[8] == 'W' && data[9] == 'E' && data[10] == 'B' && data[11] == 'P';
}

int bimg_is_svg_bytes(const unsigned char *data, size_t len)
{
    if (!data || len < 7) {
        return 0;
    }

    size_t i = 0;

    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
        i = 3;
    }

    while (i < len && (data[i] == ' ' || data[i] == '\t' || data[i] == '\r' || data[i] == '\n')) {
        i++;
    }

    if (i >= len || data[i] != '<') {
        return 0;
    }

    if (ci_prefix(data + i, len - i, "<svg")) {
        return 1;
    }

    if (ci_prefix(data + i, len - i, "<?xml") || ci_prefix(data + i, len - i, "<!doctype svg") ||
        ci_prefix(data + i, len - i, "<!--")) {
        return ci_find_svg_tag(data + i, len - i) ? 1 : 0;
    }

    return 0;
}

int bimg_decode_extra(const unsigned char *data, size_t len, int req_w, int req_h, int *out_w,
                      int *out_h, int *out_alpha, unsigned int **out_px)
{
    if (!data || len == 0 || !out_w || !out_h || !out_alpha || !out_px) {
        return 0;
    }

    *out_w = 0;
    *out_h = 0;
    *out_alpha = 0;
    *out_px = nullptr;

#ifdef PETRA_HAVE_WEBP
    if (bimg_is_webp_bytes(data, len)) {
        int w = 0, h = 0;
        if (!WebPGetInfo(data, len, &w, &h)) {
            return 0;
        }

        if (w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
            (size_t)w * (size_t)h > 16u * 1024u * 1024u) {
            return 0;
        }

        size_t bytes = (size_t)w * (size_t)h * 4u;

        unsigned int *px =
            (unsigned int *)VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!px) {
            return 0;
        }

        if (!WebPDecodeBGRAInto(data, len, (uint8_t *)px, bytes, w * 4)) {
            VirtualFree(px, 0, MEM_RELEASE);
            return 0;
        }

        int has_alpha = 0;
        size_t npix = (size_t)w * (size_t)h;
        for (size_t i = 0; i < npix; i++) {
            if ((px[i] >> 24) < 255u) {
                has_alpha = 1;
                break;
            }
        }
        *out_w = w;
        *out_h = h;
        *out_alpha = has_alpha;
        *out_px = px;
        return 1;
    }
#endif

#ifdef PETRA_HAVE_LUNASVG
    if (bimg_is_svg_bytes(data, len)) {
        bimg_init();
        std::unique_ptr<lunasvg::Document> doc =
            lunasvg::Document::loadFromData((const char *)data, len);

        if (!doc) {
            return 0;
        }

        double iw = doc->width(), ih = doc->height();
        if (!(iw > 0.0) || !(ih > 0.0)) {
            iw = 300.0;
            ih = 150.0;
        }

        int tw = req_w > 0 ? req_w : 0;

        int th = req_h > 0 ? req_h : 0;
        if (tw > 0 && th == 0) {
            th = (int)std::lround((double)tw * ih / iw);
        } else if (th > 0 && tw == 0) {
            tw = (int)std::lround((double)th * iw / ih);
        } else if (tw == 0 && th == 0) {
            tw = (int)std::ceil(iw);
            th = (int)std::ceil(ih);
        }

        if (tw > 2048 || th > 2048) {
            if (tw >= th) {
                th = (int)std::lround((double)th * 2048.0 / (double)tw);
                tw = 2048;
            } else {
                tw = (int)std::lround((double)tw * 2048.0 / (double)th);
                th = 2048;
            }
        }

        if (tw < 1) {
            tw = 1;
        }

        if (th < 1) {
            th = 1;
        }

        lunasvg::Bitmap bmp = doc->renderToBitmap(tw, th, 0x00000000u);

        if (bmp.isNull() || bmp.width() <= 0 || bmp.height() <= 0) {
            return 0;
        }

        int w = bmp.width(), h = bmp.height(), stride = bmp.stride();
        size_t bytes = (size_t)w * (size_t)h * 4u;

        unsigned int *px =
            (unsigned int *)VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!px) {
            return 0;
        }

        const uint8_t *src = bmp.data();
        for (int y = 0; y < h; y++) {
            const uint32_t *srow = (const uint32_t *)(src + (size_t)y * (size_t)stride);
            uint32_t *drow = px + (size_t)y * (size_t)w;
            for (int x = 0; x < w; x++) {
                uint32_t p = srow[x];

                unsigned a = p >> 24;
                if (a == 0u) {
                    drow[x] = 0u;
                } else if (a == 255u) {
                    drow[x] = p;
                } else {
                    unsigned r = (((p >> 16) & 0xFFu) * 255u + a / 2u) / a;
                    unsigned g = (((p >> 8) & 0xFFu) * 255u + a / 2u) / a;
                    unsigned b = ((p & 0xFFu) * 255u + a / 2u) / a;

                    if (r > 255u) {
                        r = 255u;
                    }

                    if (g > 255u) {
                        g = 255u;
                    }

                    if (b > 255u) {
                        b = 255u;
                    }

                    drow[x] = (a << 24) | (r << 16) | (g << 8) | b;
                }
            }
        }
        *out_w = w;
        *out_h = h;
        *out_alpha = 1;
        *out_px = px;
        return 1;
    }
#endif
    return 0;
}

} /* extern "C" */

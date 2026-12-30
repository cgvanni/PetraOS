/* browser_font.cpp - TrueType UTF-8 font rasterizer & thread-safe glyph cache
 * backed by stb_truetype.h + bundled Liberation TTF fonts.
 */
#define _CRT_SECURE_NO_WARNINGS
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "browser_font.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef PETRA_HAVE_STB_TRUETYPE
#define STB_TRUETYPE_IMPLEMENTATION
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244 4267 4456)
#endif
#include "stb_truetype.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#endif

namespace
{

enum {
    BFONT_FB_DEJAVU_MONO = BFONT_COUNT,
    BFONT_FB_DEJAVU_SANS,
    BFONT_FB_NOTO_SYMBOLS2,
    BFONT_FB_NOTO_EMOJI,
    BFONT_FB_UNIFONT,
    BFONT_TOTAL_COUNT
};

static const char *const kFontFiles[BFONT_TOTAL_COUNT] = {"LiberationSans-Regular.ttf",
                                                          "LiberationSans-Bold.ttf",
                                                          "LiberationSans-Italic.ttf",
                                                          "LiberationSans-BoldItalic.ttf",
                                                          "LiberationSerif-Regular.ttf",
                                                          "LiberationSerif-Bold.ttf",
                                                          "LiberationSerif-Italic.ttf",
                                                          "LiberationMono-Regular.ttf",
                                                          "LiberationMono-Bold.ttf",
                                                          "DejaVuSansMono.ttf",
                                                          "DejaVuSans.ttf",
                                                          "NotoSansSymbols2-Regular.ttf",
                                                          "NotoEmoji-Regular.ttf",
                                                          "Unifont.otf"};

static const char *const kThirdPartyPaths[BFONT_TOTAL_COUNT] = {
    "third_party\\liberation-fonts\\LiberationSans-Regular.ttf",
    "third_party\\liberation-fonts\\LiberationSans-Bold.ttf",
    "third_party\\liberation-fonts\\LiberationSans-Italic.ttf",
    "third_party\\liberation-fonts\\LiberationSans-BoldItalic.ttf",
    "third_party\\liberation-fonts\\LiberationSerif-Regular.ttf",
    "third_party\\liberation-fonts\\LiberationSerif-Bold.ttf",
    "third_party\\liberation-fonts\\LiberationSerif-Italic.ttf",
    "third_party\\liberation-fonts\\LiberationMono-Regular.ttf",
    "third_party\\liberation-fonts\\LiberationMono-Bold.ttf",
    "third_party\\dejavu-fonts\\ttf\\DejaVuSansMono.ttf",
    "third_party\\dejavu-fonts\\ttf\\DejaVuSans.ttf",
    "third_party\\noto-symbols2\\NotoSansSymbols2-Regular.ttf",
    "third_party\\noto-emoji\\NotoEmoji-Regular.ttf",
    "third_party\\unifont\\unifont-16.0.02.otf"};

#ifdef PETRA_HAVE_STB_TRUETYPE

struct TtfFace {
    unsigned char *data;
    size_t size;
    stbtt_fontinfo info;
    int ascent, descent, line_gap;
    int loaded;
    char path[300];
};

/* Open-addressed LRU glyph cache */
static const int kGlyphCap = 4096;

struct GlyphSlot {
    uint64_t key; /* ((uint64_t)face << 40) | ((uint64_t)px << 24) | cp */
    uint32_t stamp;
    int16_t adv;
    int16_t xoff, yoff;
    uint16_t w, h;
    uint8_t *alpha; /* w * h coverage bytes */
    uint8_t used;
};

static SRWLOCK g_font_lock = SRWLOCK_INIT;
static int g_inited = 0;
static int g_avail = 0;
static TtfFace g_faces[BFONT_TOTAL_COUNT];
static GlyphSlot g_glyphs[kGlyphCap];
static uint32_t g_glyph_clock = 1;

static bool ci_contains(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) {
        return false;
    }

    size_t nlen = std::strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i]) {
            char a = p[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') {
                a = (char)(a + 32);
            }

            if (b >= 'A' && b <= 'Z') {
                b = (char)(b + 32);
            }

            if (a != b) {
                break;
            }

            i++;
        }

        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static unsigned char *read_whole_file(const char *path, size_t *out_sz)
{
    *out_sz = 0;

    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return nullptr;
    }

    DWORD hi = 0, sz = GetFileSize(h, &hi);
    if (hi != 0 || sz == 0 || sz > (16u << 20)) {
        CloseHandle(h);
        return nullptr;
    }

    unsigned char *buf = (unsigned char *)std::malloc(sz);
    if (!buf) {
        CloseHandle(h);
        return nullptr;
    }

    DWORD done = 0, got = 0;
    while (done < sz && ReadFile(h, buf + done, sz - done, &got, NULL) && got) {
        done += got;
    }
    CloseHandle(h);

    if (done != sz) {
        std::free(buf);
        return nullptr;
    }

    *out_sz = sz;
    return buf;
}

static bool try_load_face_path(int idx, const char *full)
{
    if (idx < 0 || idx >= BFONT_TOTAL_COUNT || !full || !full[0]) {
        return false;
    }

    size_t sz = 0;

    unsigned char *buf = read_whole_file(full, &sz);
    if (!buf) {
        return false;
    }

    stbtt_fontinfo info;

    int off = stbtt_GetFontOffsetForIndex(buf, 0);
    if (off < 0 || !stbtt_InitFont(&info, buf, off)) {
        std::free(buf);
        return false;
    }

    TtfFace &f = g_faces[idx];
    f.data = buf;
    f.size = sz;
    f.info = info;
    stbtt_GetFontVMetrics(&f.info, &f.ascent, &f.descent, &f.line_gap);
    f.loaded = 1;
    std::snprintf(f.path, sizeof f.path, "%s", full);
    return true;
}

static bool try_load_face(int idx, const char *dir)
{
    if (idx < 0 || idx >= BFONT_TOTAL_COUNT || !dir || !dir[0]) {
        return false;
    }

    char full[300];
    std::snprintf(full, sizeof full, "%s\\%s", dir, kFontFiles[idx]);
    return try_load_face_path(idx, full);
}

static int fallback_face(int face)
{
    if (face >= 0 && face < BFONT_TOTAL_COUNT && g_faces[face].loaded) {
        return face;
    }

    if (face == BFONT_SANS_BOLDITALIC && g_faces[BFONT_SANS_BOLD].loaded) {
        return BFONT_SANS_BOLD;
    }

    if (face == BFONT_SERIF_BOLD && g_faces[BFONT_SERIF_REG].loaded) {
        return BFONT_SERIF_REG;
    }

    if (face == BFONT_SERIF_ITALIC && g_faces[BFONT_SERIF_REG].loaded) {
        return BFONT_SERIF_REG;
    }

    if (face == BFONT_MONO_BOLD && g_faces[BFONT_MONO_REG].loaded) {
        return BFONT_MONO_REG;
    }

    if (g_faces[BFONT_SANS_REG].loaded) {
        return BFONT_SANS_REG;
    }

    for (int i = 0; i < BFONT_TOTAL_COUNT; i++) {
        if (g_faces[i].loaded) {
            return i;
        }
    }
    return -1;
}

static uint32_t utf8_next(const char *s, int len, int &pos)
{
    unsigned char c = (unsigned char)s[pos++];
    if (c < 0x80u) {
        return c;
    }

    uint32_t cp = 0;
    int extra = 0;

    if ((c & 0xE0u) == 0xC0u) {
        cp = c & 0x1Fu;
        extra = 1;
    } else if ((c & 0xF0u) == 0xE0u) {
        cp = c & 0x0Fu;
        extra = 2;
    } else if ((c & 0xF8u) == 0xF0u) {
        cp = c & 0x07u;
        extra = 3;
    } else {
        return 0xFFFDu;
    }

    if (pos + extra > len) {
        pos = len;
        return 0xFFFDu;
    }

    for (int i = 0; i < extra; i++) {
        unsigned char b = (unsigned char)s[pos + i];
        if ((b & 0xC0u) != 0x80u) {
            return 0xFFFDu;
        }

        cp = (cp << 6) | (b & 0x3Fu);
    }
    pos += extra;
    return cp;
}

static uint64_t glyph_key(int face, int px, uint32_t cp)
{
    return ((uint64_t)(face & 0xFF) << 40) | ((uint64_t)(px & 0xFFFF) << 24) | (cp & 0xFFFFFFu);
}

static uint32_t hash_key(uint64_t k)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return (uint32_t)k;
}

/* Caller holds g_font_lock exclusive */
static const GlyphSlot *glyph_get_locked(int face, int px, uint32_t cp)
{
    face = fallback_face(face);
    if (face < 0) {
        return nullptr;
    }

    if (px < 6) {
        px = 6;
    }

    if (px > 128) {
        px = 128;
    }

    uint64_t k = glyph_key(face, px, cp);
    uint32_t h = hash_key(k) & (uint32_t)(kGlyphCap - 1);
    int evict_idx = (int)h;
    uint32_t oldest = UINT32_MAX;

    for (int probe = 0; probe < 16; probe++) {
        int idx = (int)((h + (uint32_t)probe) & (uint32_t)(kGlyphCap - 1));
        GlyphSlot &s = g_glyphs[idx];

        if (s.used && s.key == k) {
            s.stamp = ++g_glyph_clock;
            return &s;
        }

        if (!s.used) {
            evict_idx = idx;
            break;
        }

        if (s.stamp < oldest) {
            oldest = s.stamp;
            evict_idx = idx;
        }
    }

    GlyphSlot &slot = g_glyphs[evict_idx];

    if (slot.used && slot.alpha) {
        std::free(slot.alpha);
        slot.alpha = nullptr;
    }

    /* Zero-width joiners and variation selectors produce invisible zero-advance glyphs. */
    if (cp == 0x200Bu || cp == 0x200Cu || cp == 0x200Du || cp == 0xFE0Eu || cp == 0xFE0Fu ||
        cp == 0xFEFFu) {
        slot.key = k;
        slot.stamp = ++g_glyph_clock;
        slot.adv = 0;
        slot.xoff = 0;
        slot.yoff = 0;
        slot.w = 0;
        slot.h = 0;
        slot.alpha = nullptr;
        slot.used = 1;
        return &slot;
    }

    int use_face = face;

    int gi = (cp <= 0x10FFFFu) ? stbtt_FindGlyphIndex(&g_faces[use_face].info, (int)cp) : 0;
    if (gi == 0 && cp <= 0x10FFFFu) {
        bool is_mono =
            (face == BFONT_MONO_REG || face == BFONT_MONO_BOLD || face == BFONT_FB_DEJAVU_MONO);
        int fb_order[6];
        int nfb = 0;

        if (use_face != BFONT_SANS_REG) {
            fb_order[nfb++] = BFONT_SANS_REG;
        }

        if (is_mono) {
            fb_order[nfb++] = BFONT_FB_DEJAVU_MONO;
        }

        fb_order[nfb++] = BFONT_FB_DEJAVU_SANS;
        fb_order[nfb++] = BFONT_FB_NOTO_SYMBOLS2;
        fb_order[nfb++] = BFONT_FB_NOTO_EMOJI;
        fb_order[nfb++] = BFONT_FB_UNIFONT;
        for (int i = 0; i < nfb; i++) {
            int cand = fb_order[i];
            if (cand == use_face || cand < 0 || cand >= BFONT_TOTAL_COUNT ||
                !g_faces[cand].loaded) {
                continue;
            }

            int gi2 = stbtt_FindGlyphIndex(&g_faces[cand].info, (int)cp);
            if (gi2 != 0) {
                use_face = cand;
                gi = gi2;
                break;
            }
        }
    }

    if (gi == 0 && cp != ' ') {
        gi = stbtt_FindGlyphIndex(&g_faces[use_face].info, '?');
    }

    const TtfFace &f = g_faces[use_face];
    float scale = stbtt_ScaleForPixelHeight(&f.info, (float)px);

    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&f.info, gi, &adv, &lsb);

    int adv_px = (int)std::lround((double)adv * scale);
    if (cp == ' ' && adv_px < 1) {
        adv_px = (px + 2) / 3;
    }

    int gw = 0, gh = 0, xoff = 0, yoff = 0;
    uint8_t *bmp = nullptr;

    if (cp != ' ' && cp != '\t' && cp != '\n' && cp != '\r' && cp != 0xA0u) {
        unsigned char *raw =
            stbtt_GetGlyphBitmap(&f.info, scale, scale, gi, &gw, &gh, &xoff, &yoff);
        if (raw && gw > 0 && gh > 0) {
            size_t nb = (size_t)gw * (size_t)gh;

            bmp = (uint8_t *)std::malloc(nb);
            if (bmp) {
                /* Slight contrast lift at small sizes so thin stems stay crisp at 96 DPI */
                if (px <= 18) {
                    for (size_t i = 0; i < nb; i++) {
                        unsigned v = raw[i];
                        v = v + ((v * (255u - v)) >> 9);
                        bmp[i] = (uint8_t)(v > 255u ? 255u : v);
                    }
                } else {
                    std::memcpy(bmp, raw, nb);
                }
            }

            stbtt_FreeBitmap(raw, nullptr);
        } else if (raw) {
            stbtt_FreeBitmap(raw, nullptr);
        }
    }

    slot.key = k;
    slot.stamp = ++g_glyph_clock;
    slot.adv = (int16_t)adv_px;
    slot.xoff = (int16_t)xoff;
    slot.yoff = (int16_t)yoff;
    slot.w = (uint16_t)(bmp ? gw : 0);
    slot.h = (uint16_t)(bmp ? gh : 0);
    slot.alpha = bmp;
    slot.used = 1;
    return &slot;
}

#endif /* PETRA_HAVE_STB_TRUETYPE */

} /* anonymous namespace */

extern "C" {

int bfont_init(void)
{
#ifndef PETRA_HAVE_STB_TRUETYPE
    return 0;
#else
    AcquireSRWLockExclusive(&g_font_lock);

    if (g_inited) {
        int ok = g_avail;
        ReleaseSRWLockExclusive(&g_font_lock);
        return ok;
    }

    g_inited = 1;

    static const char *const kDirs[] = {"C:\\PetraOS\\fonts", "C:\\PetraOS\\system\\fonts", "fonts",
                                        "build\\esp\\fonts", "third_party\\liberation-fonts"};
    const char *found_dir = nullptr;
    for (int d = 0; d < (int)(sizeof(kDirs) / sizeof(kDirs[0])); d++) {
        if (try_load_face(BFONT_SANS_REG, kDirs[d])) {
            found_dir = kDirs[d];
            break;
        }
    }
    for (int i = 0; i < BFONT_TOTAL_COUNT; i++) {
        if (g_faces[i].loaded) {
            continue;
        }

        bool ok = false;

        if (found_dir) {
            ok = try_load_face(i, found_dir);
        }

        if (!ok) {
            for (int d = 0; d < (int)(sizeof(kDirs) / sizeof(kDirs[0])); d++) {
                if (kDirs[d] == found_dir) {
                    continue;
                }

                if (try_load_face(i, kDirs[d])) {
                    ok = true;
                    break;
                }
            }
        }

        if (!ok && kThirdPartyPaths[i]) {
            try_load_face_path(i, kThirdPartyPaths[i]);
        }
    }
    for (int i = 0; i < BFONT_TOTAL_COUNT; i++) {
        if (g_faces[i].loaded) {
            g_avail = 1;
            break;
        }
    }
    int ok = g_avail;
    ReleaseSRWLockExclusive(&g_font_lock);
    return ok;
#endif
}

void bfont_shutdown(void)
{
#ifdef PETRA_HAVE_STB_TRUETYPE
    AcquireSRWLockExclusive(&g_font_lock);
    for (int i = 0; i < kGlyphCap; i++) {
        if (g_glyphs[i].alpha) {
            std::free(g_glyphs[i].alpha);
            g_glyphs[i].alpha = nullptr;
        }

        g_glyphs[i].used = 0;
    }
    for (int i = 0; i < BFONT_TOTAL_COUNT; i++) {
        if (g_faces[i].data) {
            std::free(g_faces[i].data);
            g_faces[i].data = nullptr;
        }

        g_faces[i].loaded = 0;
        g_faces[i].path[0] = 0;
    }
    g_inited = 0;
    g_avail = 0;
    ReleaseSRWLockExclusive(&g_font_lock);
#endif
}

int bfont_available(void)
{
#ifndef PETRA_HAVE_STB_TRUETYPE
    return 0;
#else
    if (!g_inited) {
        bfont_init();
    }

    return g_avail;
#endif
}

const char *bfont_path(int face)
{
#ifndef PETRA_HAVE_STB_TRUETYPE
    (void)face;
    return nullptr;
#else
    if (!g_inited) {
        bfont_init();
    }

    if (face < 0 || face >= BFONT_TOTAL_COUNT || !g_faces[face].loaded) {
        return nullptr;
    }

    return g_faces[face].path;
#endif
}

int bfont_select_face(const char *family_list, int weight, int italic)
{
    bool bold = (weight >= FW_SEMIBOLD);
    bool it = (italic != 0);
    bool is_mono = false, is_serif = false;

    if (family_list && family_list[0]) {
        /* Inspect the first matching generic/well-known hint in CSS fallback order */
        if (ci_contains(family_list, "mono") || ci_contains(family_list, "consolas") ||
            ci_contains(family_list, "courier") || ci_contains(family_list, "menlo") ||
            ci_contains(family_list, "fira code") || ci_contains(family_list, "source code") ||
            ci_contains(family_list, "jetbrains")) {
            is_mono = true;
        } else if (!ci_contains(family_list, "sans-serif") && !ci_contains(family_list, "sans") &&
                   (ci_contains(family_list, "serif") || ci_contains(family_list, "georgia") ||
                    ci_contains(family_list, "times") || ci_contains(family_list, "garamond") ||
                    ci_contains(family_list, "palatino") || ci_contains(family_list, "cambria"))) {
            is_serif = true;
        }
    }

    if (is_mono) {
        return bold ? BFONT_MONO_BOLD : BFONT_MONO_REG;
    }

    if (is_serif) {
        return bold ? BFONT_SERIF_BOLD : (it ? BFONT_SERIF_ITALIC : BFONT_SERIF_REG);
    }

    if (bold && it) {
        return BFONT_SANS_BOLDITALIC;
    }

    if (bold) {
        return BFONT_SANS_BOLD;
    }

    if (it) {
        return BFONT_SANS_ITALIC;
    }

    return BFONT_SANS_REG;
}

void bfont_metrics(int face, int px, int *out_height, int *out_ascent, int *out_descent,
                   int *out_x_height)
{
    if (px < 6) {
        px = 6;
    }

    if (px > 128) {
        px = 128;
    }

#ifdef PETRA_HAVE_STB_TRUETYPE
    if (!g_inited) {
        bfont_init();
    }

    int fi = fallback_face(face);
    if (fi >= 0) {
        const TtfFace &f = g_faces[fi];
        float scale = stbtt_ScaleForPixelHeight(&f.info, (float)px);
        int asc = (int)std::ceil((double)f.ascent * scale);
        int desc = (int)std::ceil((double)(-f.descent) * scale);
        int gap = (int)std::lround((double)f.line_gap * scale);
        int h = asc + desc + (gap > 0 ? gap : 0);

        if (asc < 1) {
            asc = px;
        }

        if (desc < 1) {
            desc = (px + 4) / 5;
        }

        if (h < asc + desc) {
            h = asc + desc;
        }

        if (out_ascent) {
            *out_ascent = asc;
        }

        if (out_descent) {
            *out_descent = desc;
        }

        if (out_height) {
            *out_height = h;
        }

        if (out_x_height) {
            *out_x_height = (asc * 2 + 1) / 3;
        }

        return;
    }
#else
    (void)face;
#endif
    if (out_ascent) {
        *out_ascent = px;
    }

    if (out_descent) {
        *out_descent = (px + 4) / 5;
    }

    if (out_height) {
        *out_height = px + (px + 4) / 5;
    }

    if (out_x_height) {
        *out_x_height = (px * 2) / 3;
    }
}

int bfont_measure_utf8(int face, int px, const char *utf8, int byte_len)
{
#ifndef PETRA_HAVE_STB_TRUETYPE
    (void)face;
    (void)px;
    (void)utf8;
    (void)byte_len;
    return 0;
#else
    if (!utf8 || !utf8[0]) {
        return 0;
    }

    if (!g_inited) {
        bfont_init();
    }

    if (!g_avail) {
        return 0;
    }

    if (byte_len < 0) {
        byte_len = (int)std::strlen(utf8);
    }

    if (byte_len <= 0) {
        return 0;
    }

    AcquireSRWLockExclusive(&g_font_lock);

    int fi = fallback_face(face);
    if (fi < 0) {
        ReleaseSRWLockExclusive(&g_font_lock);
        return 0;
    }

    float scale = stbtt_ScaleForPixelHeight(&g_faces[fi].info, (float)px);

    int sum = 0, pos = 0;
    uint32_t prev_cp = 0;
    while (pos < byte_len) {
        uint32_t cp = utf8_next(utf8, byte_len, pos);
        if (cp == '\r' || cp == '\n') {
            continue;
        }

        if (cp == '\t') {
            cp = ' ';
        }

        if (prev_cp) {
            int kern = stbtt_GetCodepointKernAdvance(&g_faces[fi].info, (int)prev_cp, (int)cp);
            if (kern) {
                sum += (int)std::lround((double)kern * scale);
            }
        }

        const GlyphSlot *g = glyph_get_locked(fi, px, cp);
        if (g) {
            sum += g->adv;
        }

        prev_cp = cp;
    }
    ReleaseSRWLockExclusive(&g_font_lock);
    return sum > 0 ? sum : 0;
#endif
}

void bfont_draw_utf8_dib(uint32_t *dib, int dib_w, int dib_h, int x, int y_top, const RECT *clip,
                         int face, int px, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha,
                         const char *utf8, int byte_len)
{
#ifndef PETRA_HAVE_STB_TRUETYPE
    (void)dib;
    (void)dib_w;
    (void)dib_h;
    (void)x;
    (void)y_top;
    (void)clip;
    (void)face;
    (void)px;
    (void)r;
    (void)g;
    (void)b;
    (void)alpha;
    (void)utf8;
    (void)byte_len;
    return;
#else
    if (!dib || dib_w <= 0 || dib_h <= 0 || !utf8 || !utf8[0] || alpha == 0) {
        return;
    }

    if (!g_inited) {
        bfont_init();
    }

    if (!g_avail) {
        return;
    }

    if (byte_len < 0) {
        byte_len = (int)std::strlen(utf8);
    }

    if (byte_len <= 0) {
        return;
    }

    int cl = clip ? (int)clip->left : 0;
    int ct = clip ? (int)clip->top : 0;
    int cr = clip ? (int)clip->right : dib_w;
    int cb = clip ? (int)clip->bottom : dib_h;

    if (cl < 0) {
        cl = 0;
    }

    if (ct < 0) {
        ct = 0;
    }

    if (cr > dib_w) {
        cr = dib_w;
    }

    if (cb > dib_h) {
        cb = dib_h;
    }

    if (cl >= cr || ct >= cb) {
        return;
    }

    int ascent = px;
    bfont_metrics(face, px, nullptr, &ascent, nullptr, nullptr);
    int baseline = y_top + ascent;

    AcquireSRWLockExclusive(&g_font_lock);

    int fi = fallback_face(face);
    if (fi < 0) {
        ReleaseSRWLockExclusive(&g_font_lock);
        return;
    }

    float scale = stbtt_ScaleForPixelHeight(&g_faces[fi].info, (float)px);

    int pen_x = x, pos = 0;
    uint32_t prev_cp = 0;
    while (pos < byte_len) {
        uint32_t cp = utf8_next(utf8, byte_len, pos);
        if (cp == '\r' || cp == '\n') {
            continue;
        }

        if (cp == '\t') {
            cp = ' ';
        }

        if (prev_cp) {
            int kern = stbtt_GetCodepointKernAdvance(&g_faces[fi].info, (int)prev_cp, (int)cp);
            if (kern) {
                pen_x += (int)std::lround((double)kern * scale);
            }
        }

        const GlyphSlot *gl = glyph_get_locked(fi, px, cp);
        if (!gl) {
            prev_cp = cp;
            continue;
        }

        if (gl->alpha && gl->w > 0 && gl->h > 0) {
            int gx0 = pen_x + gl->xoff;
            int gy0 = baseline + gl->yoff;
            int gx1 = gx0 + (int)gl->w;
            int gy1 = gy0 + (int)gl->h;
            int dx0 = gx0 > cl ? gx0 : cl;
            int dy0 = gy0 > ct ? gy0 : ct;
            int dx1 = gx1 < cr ? gx1 : cr;
            int dy1 = gy1 < cb ? gy1 : cb;

            for (int dy = dy0; dy < dy1; dy++) {
                uint32_t *dst_row = dib + (size_t)dy * (size_t)dib_w;
                const uint8_t *src_row = gl->alpha + (size_t)(dy - gy0) * (size_t)gl->w;
                for (int dx = dx0; dx < dx1; dx++) {
                    unsigned cov = src_row[dx - gx0];
                    if (!cov) {
                        continue;
                    }

                    unsigned a = (alpha == 255u) ? cov : ((cov * alpha + 127u) / 255u);
                    if (a >= 254u) {
                        dst_row[dx] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
                    } else if (a > 0u) {
                        uint32_t d = dst_row[dx];
                        unsigned ia = 255u - a;
                        unsigned dr = (r * a + ((d >> 16) & 0xFFu) * ia + 127u) / 255u;
                        unsigned dg = (g * a + ((d >> 8) & 0xFFu) * ia + 127u) / 255u;
                        unsigned db = (b * a + (d & 0xFFu) * ia + 127u) / 255u;
                        dst_row[dx] = (dr << 16) | (dg << 8) | db;
                    }
                }
            }
        }

        pen_x += gl->adv;
        prev_cp = cp;

        if (pen_x > cr + 64) {
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_font_lock);
#endif
}

} /* extern "C" */

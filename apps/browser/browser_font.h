/* browser_font.h - TrueType UTF-8 font engine and glyph cache for PetraOS browser. */
#ifndef PETRA_BROWSER_FONT_H
#define PETRA_BROWSER_FONT_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    BFONT_SANS_REG = 0,
    BFONT_SANS_BOLD,
    BFONT_SANS_ITALIC,
    BFONT_SANS_BOLDITALIC,
    BFONT_SERIF_REG,
    BFONT_SERIF_BOLD,
    BFONT_SERIF_ITALIC,
    BFONT_MONO_REG,
    BFONT_MONO_BOLD,
    BFONT_COUNT
};

/* Initializes bundled TrueType fonts (idempotent, thread-safe). Returns 1 if available. */
int  bfont_init(void);
void bfont_shutdown(void);
int  bfont_available(void);

/* Returns absolute path to a loaded font file for sharing with lunasvg, or NULL. */
const char *bfont_path(int face);

/* Selects the best loaded face for a CSS font-family list, numeric weight, and italic flag. */
int  bfont_select_face(const char *family_list, int weight, int italic);

/* Scales TrueType vertical metrics to pixel size px. */
void bfont_metrics(int face, int px, int *out_height, int *out_ascent, int *out_descent, int *out_x_height);

/* Exact pixel advance width of a UTF-8 string (byte_len < 0 means NUL-terminated). */
int  bfont_measure_utf8(int face, int px, const char *utf8, int byte_len);

/* Draws antialiased UTF-8 text directly into a 32-bit top-down BGRX DIB.
 * y_top is the top of the line box (baseline = y_top + ascent). */
void bfont_draw_utf8_dib(uint32_t *dib, int dib_w, int dib_h,
                         int x, int y_top, const RECT *clip,
                         int face, int px,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t alpha,
                         const char *utf8, int byte_len);

#ifdef __cplusplus
}
#endif
#endif /* PETRA_BROWSER_FONT_H */

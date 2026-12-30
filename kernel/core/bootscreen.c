/* bootscreen.c -- the picture on the screen while boot.c loads the boot files:
 * the desktop wallpaper with a ring that fills as bytes are read. Esc shows the
 * list of files instead.
 *
 * Everything is drawn into s_scr and copied to the framebuffer in rectangles.
 * s_wall keeps the wallpaper alone, to draw over what was there before.
 */
#include "gui.h"
#include "bootscreen.h"

#define MAX_SCR_W  4096 /* as in wm.c: the desktop does not start on a wider screen */
#define RING_R     70   /* outer and inner radius of the ring */
#define RING_HOLE  28
#define SMALL_R    25 /* the same in the header of the file list */
#define SMALL_HOLE 10
#define LIST_ROWS  13
#define LIST_W     760
#define LIST_HEAD  98
#define LIST_ROW_H 29
#define LIST_PAD   12 /* above the first and below the last row */
#define LIST_FOOT  39
#define KEY_H      21
/* Time stamp counter steps between two redraws: about 10 ms and 30 ms at 3 GHz. */
#define RING_TSC   30000000ull
#define LIST_TSC   90000000ull

enum { ROW_READING, ROW_LOADED, ROW_SKIPPED };
typedef struct Row {
    char name[2 * MAX_NAME];
    char why[48];
    u64 size;
    int state;
} Row;

int g_boot_screen;

static Surface s_wall, s_scr;
static u32 s_line[MAX_SCR_W];
static Row s_row[LIST_ROWS]; /* the last rows of the list; row n is s_row[n % LIST_ROWS] */
static u32 s_nrow;           /* rows so far */
static int s_reading;        /* the last row is being read */
static u64 s_cur_done;       /* bytes of that file read so far */
static u32 s_files, s_loaded, s_skipped;
static u64 s_bytes, s_done;
static int s_details, s_finished;
static char s_folder[MAX_NAME];
static char s_notice[3 * MAX_NAME]; /* the last file left out */
static u64 s_drawn_tsc;

/* ------------------------------------------------------------ framebuffer */

/* Copy r to the framebuffer. level < 255 mixes it with the wallpaper. Writes
   16 bytes at a time: the firmware may have mapped the framebuffer uncached,
   where the time depends on the number of writes. */
static void present(Rect r, u32 level)
{
    r = rect_and(r, rect(0, 0, s_scr.w, s_scr.h));
    if (rect_empty(r)) {
        return;
    }

    i32 n = r.x1 - r.x0;
    const __m128i ag = _mm_set1_epi32(0x0000FF00), low = _mm_set1_epi32(0xFF);
    for (i32 y = r.y0; y < r.y1; y++) {
        const u32 *src = s_scr.px + (i64)y * s_scr.pitch + r.x0;
        u32 *dst = (u32 *)(usize)g_boot.fb_base + (i64)y * g_boot.fb_pitch + r.x0;

        if (level < 255) {
            const u32 *wall = s_wall.px + (i64)y * s_wall.pitch + r.x0;
            for (i32 i = 0; i < n; i++) {
                s_line[i] = gfx_mix(src[i], wall[i], level);
            }
            src = s_line;
        }

        for (i32 i = 0; i < n;) {
            if (i + 4 <= n && !((usize)(dst + i) & 15)) {
                __m128i p = _mm_loadu_si128((const __m128i *)(src + i));

                if (!g_boot.fb_bgr) {
                    p = _mm_or_si128(_mm_and_si128(p, ag),
                                     _mm_or_si128(_mm_slli_epi32(_mm_and_si128(p, low), 16),
                                                  _mm_and_si128(_mm_srli_epi32(p, 16), low)));
                }

                _mm_stream_si128((__m128i *)(dst + i), p);
                i += 4;
            } else {
                u32 p = src[i];

                if (!g_boot.fb_bgr) {
                    p = ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
                }

                *(volatile u32 *)(dst + i) = p;
                i++;
            }
        }
    }
    _mm_sfence();
}

static void clear(Rect r) { gfx_blit(&s_scr, NULL, r.x0, r.y0, &s_wall, r); }

/* ---------------------------------------------------------------- layout */

static i32 ring_top(void)
{
    i32 y = s_scr.h * 396 / 1080, max = s_scr.h - 400; /* 400: ring, texts and keys */
    if (y > max) {
        y = max;
    }

    return y < 8 ? 8 : y;
}

static i32 list_rows(void)
{
    i32 n = (s_scr.h - LIST_HEAD - 2 * LIST_PAD - LIST_FOOT - 140) / LIST_ROW_H;
    return n > LIST_ROWS ? LIST_ROWS : n;
}

static Rect list_rect(void)
{
    i32 w = s_scr.w - 40 < LIST_W ? s_scr.w - 40 : LIST_W;
    i32 h = LIST_HEAD + 2 * LIST_PAD + list_rows() * LIST_ROW_H + LIST_FOOT;
    return rect_wh((s_scr.w - w) / 2, (s_scr.h - h) / 2 - s_scr.h / 35, w, h);
}

static Rect ring_rect(void)
{
    return rect_wh(s_scr.w / 2 - RING_R - 1, ring_top() - 1, 2 * RING_R + 2, 2 * RING_R + 2);
}
static Rect keys_rect(void) { return rect_wh(0, s_scr.h - 80, s_scr.w, 50); }

/* Everything between the top of the screen and the keys that is ever drawn on. */
static Rect middle_rect(void)
{
    Rect l = list_rect(), r = ring_rect();
    i32 w = s_scr.w < 1000 ? s_scr.w : 1000;
    return rect((s_scr.w - w) / 2, l.y0 < r.y0 ? l.y0 : r.y0, (s_scr.w + w) / 2, s_scr.h - 80);
}

/* --------------------------------------------------------------- drawing */

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

/* Sine and cosine of `turn` full turns, 0 <= turn < 1 (error below 0.0001). */
static void sincos_turn(float turn, float *sn, float *cs)
{
    int q = (int)(turn * 4);
    float x = (turn * 4 - (float)q) * 1.5707963f, x2 = x * x;
    float s = x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72))));
    float c = 1 - x2 / 2 * (1 - x2 / 12 * (1 - x2 / 30 * (1 - x2 / 56)));
    switch (q & 3) {
    case 0:
        *sn = s;
        *cs = c;
        break;
    case 1:
        *sn = c;
        *cs = -s;
        break;
    case 2:
        *sn = -s;
        *cs = -c;
        break;
    default:
        *sn = -c;
        *cs = s;
        break;
    }
}

/* A ring around (cx, cy), anti-aliased. The part `done` (0..1), clockwise from
   the top, has the colour `fill`, the rest `track`. */
static void draw_ring(i32 cx, i32 cy, i32 outer, i32 inner, float done, u32 fill, u32 track)
{
    float sn = 0, cs = 1;

    if (done > 0 && done < 1) {
        sincos_turn(done, &sn, &cs);
    }

    for (i32 y = cy - outer; y < cy + outer; y++) {
        for (i32 x = cx - outer; x < cx + outer; x++) {
            float dx = (float)(x - cx) + 0.5f, dy = (float)(y - cy) + 0.5f;
            float d = gfx_sqrt(dx * dx + dy * dy);

            float cov = clamp01((float)outer - d + 0.5f) * clamp01(d - (float)inner + 0.5f);
            if (cov <= 0) {
                continue;
            }

            float part = done >= 1 ? 1.0f : 0.0f;

            if (done > 0 && done < 1) {
                /* Clockwise after the top, and before the end at (sn, -cs): both up
                   to half a turn, one of the two beyond it. */
                float a = clamp01(dx + 0.5f), b = clamp01(0.5f - (dx * cs + dy * sn));
                part = done <= 0.5f ? (a < b ? a : b) : (a > b ? a : b);
            }

            u32 *p = &s_scr.px[(i64)y * s_scr.pitch + x];
            *p = gfx_mix(gfx_mix(fill, track, (u32)(part * 255 + 0.5f)), *p,
                         (u32)(cov * 255 + 0.5f));
        }
    }
}

static float progress(void)
{
    if (s_finished) {
        return 1;
    }

    if (!s_bytes || s_done >= s_bytes) {
        return s_bytes ? 1.0f : 0.0f;
    }

    return (float)(s_done * 10000 / s_bytes) / 10000;
}

static void text_centred(i32 y, const Font *f, const char *s, u32 color)
{
    i32 n = gfx_text_fit(f, s, -1, s_scr.w - 40);
    gfx_text(&s_scr, NULL, (s_scr.w - gfx_text_w(f, s, n)) / 2, y, f, s, n, color, -1);
}

static void text_right(i32 x1, i32 y, const Font *f, const char *s, u32 color)
{
    gfx_text(&s_scr, NULL, x1 - gfx_text_w(f, s, -1), y, f, s, -1, color, -1);
}

/* A row of keys and what they do, centred near the lower edge. */
static void draw_keys(const char *const (*keys)[2], int n)
{
    const Font *f = &font_ui_sm;
    i32 w = -44, y = s_scr.h - 48 - KEY_H + 6;
    for (int i = 0; i < n; i++) {
        w += gfx_text_w(f, keys[i][0], -1) + 24 + gfx_text_w(f, keys[i][1], -1) + 44;
    }
    i32 x = (s_scr.w - w) / 2;
    for (int i = 0; i < n; i++) {
        i32 kw = gfx_text_w(f, keys[i][0], -1) + 16;
        gfx_round(&s_scr, NULL, rect_wh(x, y, kw, KEY_H), 5, C_SURFACE0);
        gfx_round_frame(&s_scr, NULL, rect_wh(x, y, kw, KEY_H), 5, C_SURFACE1);
        gfx_text(&s_scr, NULL, x + 8, y + (KEY_H - f->height) / 2, f, keys[i][0], -1, C_TEXT, -1);
        x += kw + 8;
        x = gfx_text(&s_scr, NULL, x, y + (KEY_H - f->height) / 2, f, keys[i][1], -1, C_SUBTEXT,
                     -1) +
            44;
    }
}

static void draw_main(void)
{
    char buf[64];
    i32 y = ring_top();
    draw_ring(s_scr.w / 2, y + RING_R, RING_R, RING_HOLE, progress(), C_BLUE, C_MANTLE);
    y += 2 * RING_R + 36;
    text_centred(y, &font_ui_lg, "PetraOS", C_TEXT);
    y += font_ui_lg.height + 8;
    text_centred(y, &font_ui, s_finished ? "Starting" : "Loading files", C_SUBTEXT);

    if (!s_skipped) {
        return;
    }

    y += font_ui.height + 28;

    if (s_skipped > 1) {
        ksnprintf(buf, sizeof buf, "%u items could not be loaded", s_skipped);
    }

    text_centred(y, &font_ui_bold, s_skipped > 1 ? buf : s_notice, C_YELLOW);
    y += font_ui_bold.height + 6;
    text_centred(y, &font_ui,
                 s_skipped > 1 ? "PetraOS will start without them."
                               : "PetraOS will start without it.",
                 C_TEXT);
}

static void size_text(char *buf, usize cap, u64 size)
{
    if (size >= 1024 * 1024) {
        ksnprintf(buf, cap, "%llu.%llu MB", size >> 20, (size & 0xFFFFF) * 10 >> 20);
    } else if (size >= 1024) {
        ksnprintf(buf, cap, "%llu KB", (size + 512) / 1024);
    } else {
        ksnprintf(buf, cap, "%llu bytes", size);
    }
}

static void draw_list(void)
{
    char buf[80], num[24];
    Rect r = list_rect();
    i32 x0 = r.x0 + 28, x1 = r.x1 - 28, y = r.y0;
    gfx_round(&s_scr, NULL, r, 10, C_MANTLE);
    gfx_round_frame(&s_scr, NULL, r, 10, C_SURFACE1);

    draw_ring(x0 + SMALL_R, y + LIST_HEAD / 2, SMALL_R, SMALL_HOLE, progress(), C_BLUE, C_SURFACE0);
    gfx_text(&s_scr, NULL, x0 + 70, y + 25, &font_ui_lg, s_finished ? "Starting" : "Loading files",
             -1, C_TEXT, -1);
    ksnprintf(buf, sizeof buf, "%u of %u loaded", s_loaded, s_files);
    gfx_text(&s_scr, NULL, x0 + 70, y + 56, &font_ui, buf, -1, C_SUBTEXT, -1);
    text_right(x1, y + (LIST_HEAD - font_ui.height) / 2, &font_ui, "Version " PETRA_VERSION,
               C_SUBTEXT);
    y += LIST_HEAD;
    gfx_fill(&s_scr, NULL, rect(r.x0 + 1, y - 1, r.x1 - 1, y), C_SURFACE0);

    y += LIST_PAD;
    u32 rows = (u32)list_rows(), first = s_nrow > rows ? s_nrow - rows : 0;
    for (u32 i = first; i < s_nrow; i++, y += LIST_ROW_H) {
        const Row *row = &s_row[i % LIST_ROWS];
        i32 ty = y + (LIST_ROW_H - font_mono.height) / 2;
        u32 color = row->state == ROW_READING   ? C_TEXT
                    : row->state == ROW_SKIPPED ? C_YELLOW
                                                : C_SUBTEXT;

        if (row->state == ROW_READING) {
            gfx_fill(&s_scr, NULL, rect(r.x0 + 1, y, r.x1 - 1, y + LIST_ROW_H), C_SURFACE0);
        }

        size_text(num, sizeof num, row->size);
        ksnprintf(buf, sizeof buf, "%s%s", row->state == ROW_READING ? "loading, " : "",
                  row->state == ROW_SKIPPED ? row->why : num);
        i32 room = x1 - x0 - gfx_text_w(&font_mono, buf, -1) - 16;
        gfx_text(&s_scr, NULL, x0, ty, &font_mono, row->name,
                 gfx_text_fit(&font_mono, row->name, -1, room), color, -1);
        text_right(x1, ty, &font_mono, buf, color);
    }

    y = r.y1 - LIST_FOOT;
    gfx_fill(&s_scr, NULL, rect(r.x0 + 1, y, r.x1 - 1, y + 1), C_SURFACE0);
    y += (LIST_FOOT - font_ui_sm.height) / 2;
    ksnprintf(buf, sizeof buf, "Boot folder: %s", s_folder);
    gfx_text(&s_scr, NULL, x0, y, &font_ui_sm, buf, -1, C_SUBTEXT, -1);
    ksnprintf(buf, sizeof buf, "Screen: %u x %u", g_boot.fb_width, g_boot.fb_height);
    text_right(x1, y, &font_ui_sm, buf, C_SUBTEXT);
}

static void draw_all(void)
{
    static const char *const show[1][2] = {{"Esc", "Show details"}};
    static const char *const hide[1][2] = {{"Esc", "Hide details"}};
    clear(middle_rect());
    clear(keys_rect());

    if (s_details) {
        draw_list();
    } else {
        draw_main();
    }

    draw_keys(s_details ? hide : show, 1);
    present(middle_rect(), 255);
    present(keys_rect(), 255);
    s_drawn_tsc = __rdtsc();
}

/* Show the progress, unless that was done a moment ago. */
static void update(void)
{
    u64 now = __rdtsc();
    if (now - s_drawn_tsc < (s_details ? LIST_TSC : RING_TSC)) {
        return;
    }

    s_drawn_tsc = now;
    Rect r = s_details ? list_rect() : ring_rect();
    clear(r);

    if (s_details) {
        draw_list();
    } else {
        draw_ring(s_scr.w / 2, ring_top() + RING_R, RING_R, RING_HOLE, progress(), C_BLUE,
                  C_MANTLE);
    }

    present(r, 255);
}

/* ---------------------------------------------------------- called by boot.c */

u64 bootscreen_memory(void)
{
    if (!g_boot.fb_base || g_boot.fb_width < 640 || g_boot.fb_height < 480 ||
        g_boot.fb_width > MAX_SCR_W || g_boot.fb_pitch < g_boot.fb_width) {
        return 0;
    }

    return 2ull * g_boot.fb_width * g_boot.fb_height * 4;
}

void bootscreen_begin(void *mem)
{
    s_wall.px = mem;
    s_wall.w = s_wall.pitch = (i32)g_boot.fb_width;
    s_wall.h = (i32)g_boot.fb_height;
    s_scr = s_wall;
    s_scr.px = s_wall.px + (i64)s_wall.w * s_wall.h;
    desktop_draw_wallpaper(&s_wall);
    clear(rect(0, 0, s_scr.w, s_scr.h));
    present(rect(0, 0, s_scr.w, s_scr.h), 255);
    draw_all();
    g_boot_screen = 1;
}

void bootscreen_total(const char *folder, u32 files, u64 bytes)
{
    kstrlcpy(s_folder, folder, sizeof s_folder);
    s_files = files;
    s_bytes = bytes;
}

static Row *add_row(const char *name, u64 size, int state)
{
    Row *row = &s_row[s_nrow++ % LIST_ROWS];
    kstrlcpy(row->name, name, sizeof row->name);
    row->size = size;
    row->state = state;
    return row;
}

void bootscreen_file(const char *name, u64 size)
{
    if (!g_boot_screen) {
        return;
    }

    add_row(name, size, ROW_READING);
    s_reading = 1;
    s_cur_done = 0;
    update();
}

void bootscreen_read(u64 bytes)
{
    if (!g_boot_screen) {
        return;
    }

    s_done += bytes;
    s_cur_done += bytes;
    update();
}

void bootscreen_loaded(void)
{
    if (!g_boot_screen) {
        return;
    }

    s_row[(s_nrow - 1) % LIST_ROWS].state = ROW_LOADED;
    s_reading = 0;
    s_loaded++;
}

void bootscreen_skip(const char *name, const char *why)
{
    Row *row;

    if (!g_boot_screen) {
        return;
    }

    if (s_reading) {
        row = &s_row[(s_nrow - 1) % LIST_ROWS];
        row->state = ROW_SKIPPED;
        s_done += row->size - s_cur_done; /* so that the ring still ends full */
        s_reading = 0;
    } else {
        row = add_row(name, 0, ROW_SKIPPED);
    }

    kstrlcpy(row->why, why, sizeof row->why);
    ksnprintf(s_notice, sizeof s_notice, "%s %s", row->name, why);
    s_skipped++;
    draw_all();
}

void bootscreen_toggle_details(void)
{
    s_details = !s_details;
    draw_all();
}

int bootscreen_details(void) { return s_details; }

void bootscreen_done(void)
{
    s_finished = 1;
    draw_all();
}

void bootscreen_fade(u32 level)
{
    present(middle_rect(), level);
    present(keys_rect(), level);
}

void bootscreen_fail(const char *text, const char *code)
{
    static const char *const keys[2][2] = {{"Enter", "Restart"}, {"Esc", "Return to firmware"}};
    i32 y = ring_top(), w = gfx_text_w(&font_mono, code, -1) + 40;
    clear(middle_rect());
    clear(keys_rect());
    draw_ring(s_scr.w / 2, y + RING_R, RING_R, RING_HOLE, 1, C_RED, C_RED);
    y += 2 * RING_R + 36;
    text_centred(y, &font_ui_lg, "PetraOS cannot start", C_TEXT);
    y += font_ui_lg.height + 8;
    text_centred(y, &font_ui, text, C_TEXT);
    y += font_ui.height + 28;
    Rect box = rect_wh((s_scr.w - w) / 2, y, w, font_mono.height + 26);
    gfx_round(&s_scr, NULL, box, 8, C_MANTLE);
    gfx_round_frame(&s_scr, NULL, box, 8, C_SURFACE1);
    text_centred(y + 13, &font_mono, code, C_SUBTEXT);
    draw_keys(keys, 2);
    present(middle_rect(), 255);
    present(keys_rect(), 255);
}

/* desktop.c -- what the user sees around the windows: wallpaper, the bottom
 * panel (launcher, window list, screenshot button, network chip, system
 * meters, clock), the application menu, the terminal window that hosts the
 * console, floating toast notifications, PNG screenshots, and message boxes.
 * Everything here is an ordinary client of the window manager.
 */
#include "gui.h"
#include "net.h"
#include "disk.h"
#include "dev.h"
#include "file32.h"
#include "sync.h"
#include "audio.h"
#include "wifi.h"
#include "petra_dev_abi.h"

/* ------------------------------------------------------------ wallpaper */

static Surface s_wall;

const Surface *desktop_wallpaper(void) { return &s_wall; }

/* Deep obsidian-indigo gradient with a 3-point aurora mesh and two subtle
   geometric contour arcs. Computed in 8.8 fixed point and ordered-dithered
   down to 8 bits, so there is no banding. */
void desktop_draw_wallpaper(Surface *s)
{
    static const u8 bayer[8][8] = {
        {0, 32, 8, 40, 2, 34, 10, 42},  {48, 16, 56, 24, 50, 18, 58, 26},
        {12, 44, 4, 36, 14, 46, 6, 38}, {60, 28, 52, 20, 62, 30, 54, 22},
        {3, 35, 11, 43, 1, 33, 9, 41},  {51, 19, 59, 27, 49, 17, 57, 25},
        {15, 47, 7, 39, 13, 45, 5, 37}, {63, 31, 55, 23, 61, 29, 53, 21}};
    static const struct {
        i32 cx, cy, r, strength;
        u32 color;
    } glow[3] = {
        {815, 170, 660, 124, 0x6E4FB8}, /* twilight violet, upper right */
        {130, 865, 610, 114, 0x2665A8}, /* deep sapphire, lower left */
        {390, 330, 450, 34, 0x4A5B9A},  /* slate indigo whisper */
    };
    static const u32 top = 0x0F111C, bottom = 0x1B1E32;
    i32 W = s->w, H = s->h;
    /* Subtle concentric contour arcs centred below the lower-right edge. */
    i64 acx = (i64)W * 920 / 1000, acy = (i64)H * 1080 / 1000;
    i64 ar0 = (i64)(W < H ? W : H) * 720 / 1000;
    i64 ar1 = (i64)(W < H ? W : H) * 1040 / 1000;
    i64 band0_lo = (ar0 - 2) * (ar0 - 2), band0_hi = (ar0 + 2) * (ar0 + 2);
    i64 band1_lo = (ar1 - 2) * (ar1 - 2), band1_hi = (ar1 + 2) * (ar1 + 2);
    i64 glow_cx[3], glow_cy[3], glow_r2[3];
    u64 glow_inv[3];
    for (int g = 0; g < 3; g++) {
        glow_cx[g] = (i64)glow[g].cx * W / 1000;
        glow_cy[g] = (i64)glow[g].cy * H / 1000;
        i64 r = (i64)glow[g].r * W / 1000;
        glow_r2[g] = r > 0 ? r * r : 1;
        glow_inv[g] = (1ull << 32) / (u64)glow_r2[g];
    }
    for (i32 y = 0; y < H; y++) {
        u32 *p = s->px + (i64)y * s->pitch;
        i32 base[3];
        for (int c = 0; c < 3; c++) {
            i32 a = (top >> (16 - 8 * c)) & 255, b = (bottom >> (16 - 8 * c)) & 255;
            base[c] = (a << 8) + (b - a) * 256 * y / H;
        }
        i64 ady = (i64)y - acy;
        i64 ady2 = ady * ady;
        i64 gdy2[3];
        for (int g = 0; g < 3; g++) {
            i64 dy = (i64)y - glow_cy[g];
            gdy2[g] = dy * dy;
        }
        for (i32 x = 0; x < W; x++) {
            i32 ch[3] = {base[0], base[1], base[2]};
            for (int g = 0; g < 3; g++) {
                i64 dx = (i64)x - glow_cx[g], d2 = dx * dx + gdy2[g];

                if (d2 >= glow_r2[g]) {
                    continue;
                }

                i64 k = (i64)(((u64)(glow_r2[g] - d2) * glow_inv[g]) >> 24);
                k = k * k * glow[g].strength >> 16; /* smooth, scaled to 0..strength */
                for (int c = 0; c < 3; c++) {
                    i32 t = (i32)((glow[g].color >> (16 - 8 * c)) & 255) << 8;
                    ch[c] += (i32)((t - ch[c]) * k >> 8);
                }
            }
            /* Ultra-subtle luminous geometric arc hairlines (no floating point). */
            i64 adx = (i64)x - acx;

            i64 ad2 = adx * adx + ady2;
            if ((ad2 >= band0_lo && ad2 <= band0_hi) || (ad2 >= band1_lo && ad2 <= band1_hi)) {
                ch[0] += 7 * 256;
                ch[1] += 8 * 256;
                ch[2] += 13 * 256;
            }

            u32 d = bayer[y & 7][x & 7] * 4u, out = 0;
            for (int c = 0; c < 3; c++) {
                u32 v = ((u32)ch[c] + d) >> 8;
                out = out << 8 | (v > 255 ? 255 : v);
            }
            p[x] = out;
        }
    }
}

/* ----------------------------------------------------- minimalist icons */

#define CHAT_EXE "C:\\PetraOS\\system\\chat.exe"
static u8 s_ai_off; /* petra_ai=0 in taskbar.cfg: no AI in the menu and in Super+Space */

static int has_prefix_ci(const char *s, const char *pfx)
{
    return kstrnicmp(s, pfx, kstrlen(pfx)) == 0;
}

static u32 app_accent(const char *title)
{
    if (has_prefix_ci(title, "Terminal")) {
        return C_GREEN;
    }

    if (has_prefix_ci(title, "Files")) {
        return C_YELLOW;
    }

    if (has_prefix_ci(title, "Edit")) {
        return C_BLUE;
    }

    if (has_prefix_ci(title, "Resource") || has_prefix_ci(title, "Monitor")) {
        return C_TEAL;
    }

    if (has_prefix_ci(title, "Browser")) {
        return C_LAVENDER;
    }

    if (has_prefix_ci(title, "Clock")) {
        return C_LAVENDER;
    }

    if (has_prefix_ci(title, "Calc")) {
        return C_MAUVE;
    }

    if (has_prefix_ci(title, "Paint")) {
        return C_PINK;
    }

    if (has_prefix_ci(title, "Images")) {
        return C_ROSEWATER;
    }

    if (has_prefix_ci(title, "Screen Rec") || has_prefix_ci(title, "Recorder")) {
        return C_RED;
    }

    if (has_prefix_ci(title, "Media Play") || has_prefix_ci(title, "Player")) {
        return C_TEAL;
    }

    if (has_prefix_ci(title, "Settings")) {
        return C_MAUVE;
    }

    if (has_prefix_ci(title, "Petra AI")) {
        return C_MAUVE;
    }

    if (has_prefix_ci(title, "Plasma")) {
        return C_PEACH;
    }

    if (has_prefix_ci(title, "GDI")) {
        return C_BLUE;
    }

    return C_BLUE;
}

/* Draw a crisp 12x12 minimalist glyph at (x, y) for menus and taskbar pills. */
static void draw_app_icon(Surface *s, i32 x, i32 y, const char *name, u32 col)
{
    if (has_prefix_ci(name, "Terminal")) {
        gfx_round(s, NULL, rect_wh(x, y + 1, 12, 10), 3, 0x24273A);
        gfx_round_frame(s, NULL, rect_wh(x, y + 1, 12, 10), 3, col);
        gfx_line(s, NULL, x + 3, y + 4, x + 5, y + 6, 1, col);
        gfx_line(s, NULL, x + 5, y + 6, x + 3, y + 8, 1, col);
        gfx_fill(s, NULL, rect_wh(x + 7, y + 8, 3, 1), col);
    } else if (has_prefix_ci(name, "Files")) {
        gfx_round(s, NULL, rect_wh(x, y + 1, 6, 3), 1, col);
        gfx_round(s, NULL, rect_wh(x, y + 3, 12, 8), 2, col);
        gfx_fill(s, NULL, rect_wh(x + 2, y + 5, 8, 1), C_CRUST);
    } else if (has_prefix_ci(name, "Edit")) {
        gfx_round_frame(s, NULL, rect_wh(x + 1, y, 10, 12), 2, col);
        gfx_fill(s, NULL, rect_wh(x + 3, y + 3, 6, 1), col);
        gfx_fill(s, NULL, rect_wh(x + 3, y + 6, 6, 1), col);
        gfx_fill(s, NULL, rect_wh(x + 3, y + 9, 4, 1), col);
    } else if (has_prefix_ci(name, "Resource") || has_prefix_ci(name, "Monitor")) {
        gfx_round_frame(s, NULL, rect_wh(x, y + 1, 12, 10), 3, col);
        gfx_line(s, NULL, x + 2, y + 7, x + 4, y + 7, 1, col);
        gfx_line(s, NULL, x + 4, y + 7, x + 6, y + 3, 1, col);
        gfx_line(s, NULL, x + 6, y + 3, x + 8, y + 8, 1, col);
        gfx_line(s, NULL, x + 8, y + 8, x + 10, y + 6, 1, col);
    } else if (has_prefix_ci(name, "Browser")) {
        gfx_ellipse(s, NULL, rect_wh(x, y, 12, 12), 0, 0, col, 1);
        gfx_ellipse(s, NULL, rect_wh(x + 3, y, 6, 12), 0, 0, col, 1);
        gfx_fill(s, NULL, rect_wh(x + 1, y + 6, 10, 1), col);
    } else if (has_prefix_ci(name, "Clock")) {
        gfx_ellipse(s, NULL, rect_wh(x, y, 12, 12), 0, 0, col, 1);
        gfx_fill(s, NULL, rect_wh(x + 6, y + 3, 1, 4), col);
        gfx_fill(s, NULL, rect_wh(x + 6, y + 6, 3, 1), col);
    } else if (has_prefix_ci(name, "Calc")) {
        gfx_round_frame(s, NULL, rect_wh(x + 1, y, 10, 12), 2, col);
        gfx_fill(s, NULL, rect_wh(x + 3, y + 2, 6, 2), col);
        gfx_fill(s, NULL, rect_wh(x + 3, y + 6, 2, 2), col);
        gfx_fill(s, NULL, rect_wh(x + 7, y + 6, 2, 2), col);
        gfx_fill(s, NULL, rect_wh(x + 3, y + 9, 2, 1), col);
        gfx_fill(s, NULL, rect_wh(x + 7, y + 9, 2, 1), col);
    } else if (has_prefix_ci(name, "Paint")) {
        gfx_ellipse(s, NULL, rect_wh(x, y, 12, 12), 0, 0, col, 1);
        gfx_round(s, NULL, rect_wh(x + 3, y + 3, 3, 3), 2, C_BLUE);
        gfx_round(s, NULL, rect_wh(x + 7, y + 4, 3, 3), 2, C_YELLOW);
        gfx_round(s, NULL, rect_wh(x + 4, y + 7, 3, 3), 2, C_GREEN);
    } else if (has_prefix_ci(name, "Images")) { /* a framed picture: sun and hills */
        gfx_round_frame(s, NULL, rect_wh(x, y + 1, 12, 10), 2, col);
        gfx_fill(s, NULL, rect_wh(x + 8, y + 3, 2, 2), col);
        gfx_line(s, NULL, x + 2, y + 8, x + 5, y + 5, 1, col);
        gfx_line(s, NULL, x + 5, y + 5, x + 7, y + 7, 1, col);
        gfx_line(s, NULL, x + 7, y + 7, x + 9, y + 6, 1, col);
    } else if (has_prefix_ci(name, "Petra AI")) { /* a four-pointed star */
        for (i32 i = 0; i < 6; i++) {
            i32 k = i * i / 12; /* half width: 0 at the tip */
            gfx_fill(s, NULL, rect(x + 5 - k, y + i, x + 7 + k, y + i + 1), col);
            gfx_fill(s, NULL, rect(x + 5 - k, y + 11 - i, x + 7 + k, y + 12 - i), col);
            gfx_fill(s, NULL, rect(x + i, y + 5 - k, x + i + 1, y + 7 + k), col);
            gfx_fill(s, NULL, rect(x + 11 - i, y + 5 - k, x + 12 - i, y + 7 + k), col);
        }
    } else if (has_prefix_ci(name, "Settings")) {
        gfx_fill(s, NULL, rect_wh(x + 5, y, 2, 12), col);
        gfx_fill(s, NULL, rect_wh(x, y + 5, 12, 2), col);
        gfx_fill(s, NULL, rect_wh(x + 2, y + 2, 2, 2), col);
        gfx_fill(s, NULL, rect_wh(x + 8, y + 2, 2, 2), col);
        gfx_fill(s, NULL, rect_wh(x + 2, y + 8, 2, 2), col);
        gfx_fill(s, NULL, rect_wh(x + 8, y + 8, 2, 2), col);
        gfx_round(s, NULL, rect_wh(x + 2, y + 2, 8, 8), 4, col);
        gfx_round(s, NULL, rect_wh(x + 4, y + 4, 4, 4), 2, C_MANTLE);
    } else if (has_prefix_ci(name, "Screenshot")) {
        gfx_round(s, NULL, rect_wh(x + 4, y + 1, 4, 2), 1, col);
        gfx_round_frame(s, NULL, rect_wh(x, y + 2, 12, 9), 2, col);
        gfx_ellipse(s, NULL, rect_wh(x + 3, y + 4, 6, 6), 0, 0, col, 1);
    } else if (has_prefix_ci(name, "Screen Rec") || has_prefix_ci(name, "Recorder")) {
        gfx_ellipse(s, NULL, rect_wh(x, y, 12, 12), 0, 0, col, 1);
        gfx_round(s, NULL, rect_wh(x + 3, y + 3, 6, 6), 3, C_RED);
    } else if (has_prefix_ci(name, "Media Play") || has_prefix_ci(name, "Player")) {
        gfx_round_frame(s, NULL, rect_wh(x, y + 1, 12, 10), 2, col);
        gfx_line(s, NULL, x + 4, y + 3, x + 4, y + 8, 1, col);
        gfx_line(s, NULL, x + 5, y + 4, x + 5, y + 7, 1, col);
        gfx_line(s, NULL, x + 6, y + 4, x + 6, y + 7, 1, col);
        gfx_line(s, NULL, x + 7, y + 5, x + 8, y + 6, 1, col);
    } else if (has_prefix_ci(name, "Shut") || has_prefix_ci(name, "Reboot")) {
        gfx_ellipse(s, NULL, rect_wh(x + 1, y + 1, 10, 10), 0, 0, col, 1);
        gfx_fill(s, NULL, rect_wh(x + 5, y, 2, 6), col);
    } else {
        gfx_round(s, NULL, rect_wh(x + 1, y + 1, 10, 10), 5, col);
        gfx_round(s, NULL, rect_wh(x + 4, y + 4, 4, 4), 2, C_MANTLE);
    }
}

/* ------------------------------------------------------------- terminal */

#define TERM_PAD_X  12
#define TERM_PAD_Y  10
#define TERM_SB_W   12
#define TERM_LINE_H (font_mono.height + CON_LINE_PAD)

/* One terminal window; s_terms[i] shows console i. The first terminal is
   made by desktop_init and is only hidden when closed; the others are made
   by desktop_open_terminal and destroyed when closed. */
typedef struct Term {
    Window *w; /* NULL = no window */
    int sb_drag, sb_hover;
    u32 sb_total, sb_vis, sb_off;
    int sb_state;
    Rect badge_rc;
    i32 sb_drag_y;
    u32 sb_drag_off;
    int sel_drag;
    u64 sel_ar;
    u32 sel_ac;
    u64 click_tick;
    i32 click_x, click_y;
} Term;

static Term s_terms[MAX_CONSOLES];
static int s_term_dirty;
static int s_term_last; /* console of the terminal that last had the focus */
static char s_term_paste_buf[1024];

static int term_id(const Term *t) { return (int)(t - s_terms); }

static void term_paste_clipboard(Term *t)
{
    int id = term_id(t);

    if (con_has_sel() == CON_SEL_MOUSE) {
        con_clear_sel();
    }

    con_scroll_to(0);

    if (input_in_readline(id)) {
        input_push(id, (char)KEY_PASTE);
        return;
    }

    u32 n = clip_get_text(s_term_paste_buf, (u32)sizeof s_term_paste_buf);
    for (u32 i = 0; i < n; i++) {
        char ch = s_term_paste_buf[i];
        if (ch == '\r') {
            continue;
        }

        if (ch == '\n' || ch == '\t' || (ch >= 32 && ch < 127)) {
            input_push(id, ch);
        }
    }
}

static void term_update_mouse_sel(Term *t, i32 x, i32 y)
{
    u64 br = 0;
    u32 bc = 0;
    con_cell_from_xy(x - TERM_PAD_X, y - TERM_PAD_Y, &br, &bc);

    if (br < t->sel_ar || (br == t->sel_ar && bc < t->sel_ac)) {
        con_set_sel(CON_SEL_MOUSE, br, bc, t->sel_ar, t->sel_ac + 1);
    } else {
        con_set_sel(CON_SEL_MOUSE, t->sel_ar, t->sel_ac, br, bc + 1);
    }
}

static void term_notify(void)
{
    s_term_dirty = 1;
    wm_request_frame();
}

static void term_draw_chrome(Term *t)
{
    if (!t->w) {
        return;
    }

    Surface c = wm_client(t->w);
    u32 total = 0, vis = 0, off = 0;
    con_scroll_info(&total, &vis, &off);

    int sb_state = (t->sb_drag ? 2 : 0) | (t->sb_hover ? 1 : 0);
    if (total == t->sb_total && vis == t->sb_vis && off == t->sb_off && sb_state == t->sb_state) {
        return;
    }

    t->sb_total = total;
    t->sb_vis = vis;
    t->sb_off = off;
    t->sb_state = sb_state;

    i32 sbx = c.w - TERM_SB_W;
    i32 sby0 = TERM_PAD_Y, sby1 = c.h - TERM_PAD_Y;
    i32 sbh = sby1 - sby0;
    /* Clear right padding and scrollbar gutter so any badge overhang is erased. */
    Rect gutter = rect(c.w - TERM_SB_W - TERM_PAD_X, 0, c.w, c.h);
    gfx_fill(&c, NULL, gutter, C_BASE);

    if (total > vis && sbh > 24) {
        u32 max_off = total - vis;
        gfx_round(&c, NULL, rect(sbx, sby0, sbx + 8, sby1), 4, 0x161724);

        i32 th = (i32)((u64)sbh * vis / total);
        if (th < 26) {
            th = 26;
        }

        if (th > sbh) {
            th = sbh;
        }

        /* off == 0 is at the bottom, off == max_off is at the top */
        i32 ty = sby0 + (i32)((u64)(sbh - th) * (max_off - off) / max_off);
        u32 col = t->sb_drag ? C_BLUE : t->sb_hover ? C_LAVENDER : C_SURFACE2;
        gfx_round(&c, NULL, rect(sbx + 1, ty, sbx + 7, ty + th), 3, col);
    }

    wm_damage(t->w, gutter);

    if (!rect_empty(t->badge_rc)) {
        wm_damage(t->w, t->badge_rc);
        t->badge_rc = rect(0, 0, 0, 0);
    }

    /* When scrolled up into history, draw a top-right badge */
    if (off > 0) {
        char badge[32];
        int n = ksnprintf(badge, sizeof badge, "^ %u lines", off);
        i32 bw = gfx_text_w(&font_ui_sm, badge, n) + 16, bh = font_ui_sm.height + 6;

        i32 bx = sbx - bw - 8, by = TERM_PAD_Y + 2;
        if (bx > TERM_PAD_X) {
            Rect br = rect_wh(bx, by, bw, bh);
            gfx_round(&c, NULL, br, 7, C_SURFACE0);
            gfx_round_frame(&c, NULL, br, 7, C_BLUE);
            gfx_text(&c, NULL, bx + 8, by + 3, &font_ui_sm, badge, n, C_LAVENDER, -1);
            t->badge_rc = br;
            wm_damage(t->w, br);
        }
    }
}

static void term_attach(Term *t)
{
    Surface c = wm_client(t->w);
    gfx_fill(&c, NULL, rect(0, 0, c.w, c.h), C_BASE);
    i32 tw = c.w - 2 * TERM_PAD_X - TERM_SB_W;
    i32 th = c.h - 2 * TERM_PAD_Y;

    if (tw < font_mono.advance) {
        tw = font_mono.advance;
    }

    if (th < TERM_LINE_H) {
        th = TERM_LINE_H;
    }

    t->sb_total = ~0u;
    t->badge_rc = rect(0, 0, 0, 0);
    con_attach(gfx_sub(&c, rect(TERM_PAD_X, TERM_PAD_Y, TERM_PAD_X + tw, TERM_PAD_Y + th)),
               term_notify);
    term_draw_chrome(t);
    wm_damage_all(t->w);
}

static void term_sb_set_from_y(Term *t, i32 y)
{
    Surface c = wm_client(t->w);
    u32 total = 0, vis = 0, off = 0;
    con_scroll_info(&total, &vis, &off);

    if (total <= vis) {
        return;
    }

    u32 max_off = total - vis;
    i32 sby0 = TERM_PAD_Y, sby1 = c.h - TERM_PAD_Y, sbh = sby1 - sby0;

    i32 th = (i32)((u64)sbh * vis / total);
    if (th < 26) {
        th = 26;
    }

    if (sbh <= th) {
        return;
    }

    i32 pos = y - sby0 - th / 2;
    if (pos < 0) {
        pos = 0;
    }

    if (pos > sbh - th) {
        pos = sbh - th;
    }

    u32 target = (u32)((u64)max_off * (u64)(sbh - th - pos) / (u64)(sbh - th));
    con_scroll_to(target);
}

/* A further terminal closes: its shell ends, the programs attached to its
   console end as by Ctrl+C, and its window goes now. The shell frees the
   console (con_close) when it has left its current command. */
static void term_close(Term *t)
{
    int id = term_id(t);
    input_hangup(id);
    proc_console_close(id, 0);
    wm_destroy(t->w);
}

/* Called with the terminal's console selected (term_event). */
static void term_handle(Term *t, Window *w, const WmEvent *e)
{
    int id = term_id(t);
    Surface c = wm_client(w);
    i32 sbx = c.w - TERM_SB_W - 6;
    switch (e->type) {
    case WE_MOUSE_WHEEL: con_scroll_by(e->button * 3); break;
    case WE_MOUSE_MOVE:
        if (t->sb_drag) {
            u32 total = 0, vis = 0, off = 0;
            con_scroll_info(&total, &vis, &off);

            if (total > vis) {
                u32 max_off = total - vis;
                i32 sbh = c.h - 2 * TERM_PAD_Y;

                i32 th = (i32)((u64)sbh * vis / total);
                if (th < 26) {
                    th = 26;
                }

                if (sbh > th) {
                    i32 dy = e->y - t->sb_drag_y;
                    i32 delta = -(i32)((i64)dy * (i64)max_off / (i64)(sbh - th));

                    i32 next = (i32)t->sb_drag_off + delta;
                    if (next < 0) {
                        next = 0;
                    }

                    con_scroll_to((u32)next);
                }
            }

            break;
        }

        if (t->sel_drag) {
            term_update_mouse_sel(t, e->x, e->y);
            break;
        }

        {
            int hov = e->x >= sbx && e->y >= TERM_PAD_Y && e->y < c.h - TERM_PAD_Y;
            if (hov != t->sb_hover) {
                t->sb_hover = hov;
                term_draw_chrome(t);
            }
        }
        break;
    case WE_MOUSE_LEAVE:
        if (t->sb_hover) {
            t->sb_hover = 0;
            term_draw_chrome(t);
        }

        break;
    case WE_MOUSE_DOWN:
        if (e->button == 0 && e->x >= sbx && e->y >= TERM_PAD_Y && e->y < c.h - TERM_PAD_Y) {
            u32 total = 0, vis = 0, off = 0;
            con_scroll_info(&total, &vis, &off);

            if (total > vis) {
                term_sb_set_from_y(t, e->y);
                con_scroll_info(&total, &vis, &off);
                t->sb_drag = 1;
                t->sb_drag_y = e->y;
                t->sb_drag_off = off;
                term_draw_chrome(t);
            }
        } else if (e->button == 0 && e->x < sbx) {
            u64 ar = 0;
            u32 ac = 0;
            con_cell_from_xy(e->x - TERM_PAD_X, e->y - TERM_PAD_Y, &ar, &ac);

            if (t->click_tick && (g_ticks - t->click_tick) * 1000 / HZ <= 400 &&
                e->x >= t->click_x - 4 && e->x <= t->click_x + 4 && e->y >= t->click_y - 4 &&
                e->y <= t->click_y + 4) {
                t->click_tick = 0;
                t->sel_drag = 0;
                con_select_word_at(ar, ac);
            } else {
                t->click_tick = g_ticks ? g_ticks : 1;
                t->click_x = e->x;
                t->click_y = e->y;
                t->sel_drag = 1;
                t->sel_ar = ar;
                t->sel_ac = ac;
                con_clear_sel();
            }
        } else if (e->button == 1) {
            int sel = con_has_sel();
            if (sel == CON_SEL_MOUSE) {
                con_copy_sel();
                con_clear_sel();
            } else if (sel == CON_SEL_LINE) {
                input_push(id, (char)KEY_COPY);
            } else {
                term_paste_clipboard(t);
            }
        }

        break;
    case WE_MOUSE_UP:
        if (t->sb_drag && e->button == 0) {
            t->sb_drag = 0;
            term_draw_chrome(t);
        }

        if (t->sel_drag && e->button == 0) {
            t->sel_drag = 0;
        }

        break;
    case WE_FOCUS:
        con_set_focused(e->down);

        if (e->down) {
            s_term_last = id;
        }

        break;
    case WE_KEY: {
        if (!e->down) {
            break;
        }

        int shift = (e->mods & MOD_SHIFT) != 0;
        int ctrl = (e->mods & MOD_CTRL) != 0;
        int alt = (e->mods & MOD_ALT) != 0;
        u32 total = 0, vis = 0, off = 0;
        con_scroll_info(&total, &vis, &off);
        int page = vis > 2 ? (int)vis - 2 : 1;

        /* Scrollback navigation: PgUp/PgDn, Shift+Up/Down, Ctrl+Home/End */
        if (e->vk == 0x21) {
            con_scroll_by(page);
            break;
        } /* PgUp */

        if (e->vk == 0x22) {
            con_scroll_by(-page);
            break;
        } /* PgDn */

        if (shift && !ctrl && e->vk == 0x26) {
            con_scroll_by(1);
            break;
        }

        if (shift && !ctrl && e->vk == 0x28) {
            con_scroll_by(-1);
            break;
        }

        if (ctrl && !shift && e->vk == 0x24) {
            con_scroll_to(total);
            break;
        }

        if (ctrl && !shift && e->vk == 0x23) {
            con_scroll_to(0);
            break;
        }

        /* Clipboard & selection shortcuts (Ctrl+C/X/V/A, Ctrl+Shift+C/V, Ctrl/Shift+Insert) */
        if (!alt && ctrl && e->vk == 'C') {
            int sel = con_has_sel();
            if (sel == CON_SEL_MOUSE) {
                con_copy_sel();
                con_clear_sel();
            } else if (sel == CON_SEL_LINE) {
                input_push(id, (char)KEY_COPY);
            } else if (!shift) {
                con_scroll_to(0);
                input_ctrl_c(id);
            }

            break;
        }

        if (!alt && ctrl && e->vk == 'X') {
            int sel = con_has_sel();
            if (sel == CON_SEL_MOUSE) {
                con_copy_sel();
                con_clear_sel();
            } else {
                con_scroll_to(0);
                input_push(id, (char)KEY_CUT);
            }

            break;
        }

        if (!alt && ((ctrl && e->vk == 'V') || (shift && !ctrl && e->vk == 0x2D))) {
            term_paste_clipboard(t);
            break;
        }

        if (!alt && ctrl && e->vk == 0x2D) { /* Ctrl+Insert: copy */
            int sel = con_has_sel();
            if (sel == CON_SEL_MOUSE) {
                con_copy_sel();
                con_clear_sel();
            } else if (sel == CON_SEL_LINE) {
                input_push(id, (char)KEY_COPY);
            }

            break;
        }

        if (!alt && ctrl && !shift && e->vk == 'A') {
            if (con_has_sel() == CON_SEL_MOUSE) {
                con_clear_sel();
            }

            con_scroll_to(0);
            input_push(id, (char)KEY_SEL_ALL);
            break;
        }

        if (e->vk == 0x1B && con_has_sel() == CON_SEL_MOUSE) {
            con_clear_sel();
            break;
        }

        /* Shell line-editing, selection & history keys */
        if (e->vk == 0x26) {
            if (con_has_sel() == CON_SEL_MOUSE) {
                con_clear_sel();
            }

            con_scroll_to(0);
            input_push(id, (char)KEY_UP);
            break;
        }

        if (e->vk == 0x28) {
            if (con_has_sel() == CON_SEL_MOUSE) {
                con_clear_sel();
            }

            con_scroll_to(0);
            input_push(id, (char)KEY_DOWN);
            break;
        }

        if (e->vk == 0x25) {
            if (con_has_sel() == CON_SEL_MOUSE) {
                con_clear_sel();
            }

            con_scroll_to(0);
            input_push(id, (char)(ctrl && shift ? KEY_CSLEFT
                                  : ctrl        ? KEY_CLEFT
                                  : shift       ? KEY_SLEFT
                                                : KEY_LEFT));
            break;
        }

        if (e->vk == 0x27) {
            if (con_has_sel() == CON_SEL_MOUSE) {
                con_clear_sel();
            }

            con_scroll_to(0);
            input_push(id, (char)(ctrl && shift ? KEY_CSRIGHT
                                  : ctrl        ? KEY_CRIGHT
                                  : shift       ? KEY_SRIGHT
                                                : KEY_RIGHT));
            break;
        }

        if (e->vk == 0x24) {
            if (con_has_sel() == CON_SEL_MOUSE) {
                con_clear_sel();
            }

            con_scroll_to(0);
            input_push(id, (char)(shift ? KEY_SHOME : KEY_HOME));
            break;
        }

        if (e->vk == 0x23) {
            if (con_has_sel() == CON_SEL_MOUSE) {
                con_clear_sel();
            }

            con_scroll_to(0);
            input_push(id, (char)(shift ? KEY_SEND : KEY_END));
            break;
        }

        if (e->vk == 0x2E) {
            if (con_has_sel() == CON_SEL_MOUSE) {
                con_clear_sel();
            }

            con_scroll_to(0);
            input_push(id, (char)KEY_DEL);
            break;
        }

        if (!e->ch || (e->mods & MOD_ALT)) {
            break;
        }

        if (con_has_sel() == CON_SEL_MOUSE) {
            con_clear_sel();
        }

        con_scroll_to(0);

        if (e->ch == 3) {
            input_ctrl_c(id);
        } else {
            input_push(id, (char)e->ch);
        }

        break;
    }
    case WE_RESIZE: term_attach(t); break;
    case WE_CLOSE:
        if (id == 0) {
            wm_show(w, 0); /* the first console lives on; the menu brings it back */
        } else {
            term_close(t);
        }

        break;
    case WE_DESTROY:
        con_detach();
        t->w = NULL;

        if (s_term_last == id) {
            s_term_last = 0;
        }

        break;
    }
}

static void term_event(Window *w, const WmEvent *e)
{
    Term *t = w->user;
    int prev = con_select(term_id(t));
    term_handle(t, w, e);
    con_select(prev);
}

/* The window of console id: 96x28 cells if the screen allows, a little above
   the middle; further terminals are placed down and right of the first. */
static Window *term_window(int id)
{
    char title[32];
    i32 cols = 96, rows = 28;
    while (cols > 40 && cols * font_mono.advance + 2 * TERM_PAD_X + TERM_SB_W + 80 > g_scr_w) {
        cols -= 8;
    }
    while (rows > 10 && rows * TERM_LINE_H + 2 * TERM_PAD_Y + PANEL_H + 80 > g_scr_h) {
        rows -= 2;
    }
    i32 cw = cols * font_mono.advance + 2 * TERM_PAD_X + TERM_SB_W;
    i32 ch = rows * TERM_LINE_H + 2 * TERM_PAD_Y;

    i32 x = (g_scr_w - cw) / 2 + 28 * id, y = (g_scr_h - PANEL_H - ch - 31) * 2 / 5 + 28 * id;
    if (x + cw + 2 > g_scr_w) {
        x = g_scr_w - cw - 2;
    }

    if (y + ch + 31 > g_scr_h - PANEL_H) {
        y = g_scr_h - PANEL_H - ch - 31;
    }

    if (x < 0) {
        x = 0;
    }

    if (y < 0) {
        y = 0;
    }

    if (id) {
        ksnprintf(title, sizeof title, "Terminal %d", id + 1);
    } else {
        kstrlcpy(title, "Terminal", sizeof title);
    }

    Term *t = &s_terms[id];
    memset(t, 0, sizeof *t);
    t->sb_total = ~0u;
    t->sb_state = -1;

    t->w = wm_create(title, x, y, cw, ch, WF_DECOR | WF_RESIZE, term_event, t, NULL);
    if (!t->w) {
        return NULL;
    }

    t->w->min_w = 32 * font_mono.advance + 2 * TERM_PAD_X + TERM_SB_W;
    t->w->min_h = 8 * TERM_LINE_H + 2 * TERM_PAD_Y;
    int prev = con_select(id);
    term_attach(t);
    con_select(prev);
    return t->w;
}

static void term_show(Term *t)
{
    wm_show(t->w, 1);
    wm_focus(t->w);
}

static void desktop_open_terminal_ex(int force_new)
{
    if (!force_new && s_terms[0].w && !s_terms[0].w->visible) {
        term_show(&s_terms[0]);
        return;
    }

    int id = con_open();
    if (id < 0) {
        char msg[80];
        ksnprintf(msg, sizeof msg, "Terminal: no console left (at most %d terminals)",
                  MAX_CONSOLES);
        desktop_toast(msg, C_RED);
        return;
    }

    if (!term_window(id)) {
        con_close(id);
        desktop_toast("Terminal: out of windows or memory", C_RED);
        return;
    }

    if (!shell_open(id)) {
        wm_destroy(s_terms[id].w);
        con_close(id);
        desktop_toast("Terminal: no thread for its shell", C_RED);
        return;
    }

    term_show(&s_terms[id]);
}

void desktop_open_terminal(void) { desktop_open_terminal_ex(0); }

/* ----------------------------------------------------- toast notification */

static Window *s_toast;
static u64 s_toast_until;
static char s_toast_msg[160];
static u32 s_toast_accent;

static void toast_close(void)
{
    if (s_toast) {
        Window *w = s_toast;
        s_toast = NULL;
        s_toast_until = 0;
        wm_destroy(w);
    }
}

static void menu_launch_app(const char *raw_path, const char *args, const char *label,
                            int injected);
static int s_toast_problem;

static void toast_event(Window *w, const WmEvent *e)
{
    (void)w;

    if (e->type == WE_MOUSE_DOWN) {
        int open = s_toast_problem;
        toast_close();

        if (open) {
            menu_launch_app("C:\\PetraOS\\system\\settings.exe", "--compatibility", "Settings", 0);
        }
    } else if (e->type == WE_DESTROY) {
        s_toast = NULL;
        s_toast_until = 0;
    }
}

static void desktop_toast_ex(const char *msg, u32 accent, u64 duration_ticks, int is_problem)
{
    if (!g_gui || !msg || !*msg) {
        return;
    }

    toast_close();
    s_toast_problem = is_problem;
    kstrlcpy(s_toast_msg, msg, sizeof s_toast_msg);
    s_toast_accent = accent ? accent : C_BLUE;

    i32 tw = 30 + gfx_text_w(&font_ui, s_toast_msg, -1) + 16;
    if (tw > g_scr_w - 28) {
        tw = g_scr_w - 28;
    }

    if (tw < 120) {
        tw = 120;
    }

    i32 th = 34;

    i32 tx = g_scr_w - tw - 14;
    if (tx < 14) {
        tx = 14;
    }

    i32 ty = g_scr_h - PANEL_H - th - 10;

    s_toast =
        wm_create("", tx, ty, tw, th, WF_POPUP | WF_TOPMOST | WF_NOFOCUS | WF_NOLIST | WF_GLASS,
                  toast_event, NULL, NULL);
    if (!s_toast) {
        s_toast_problem = 0;
        return;
    }

    Surface s = wm_client(s_toast);
    gfx_fill(&s, NULL, rect(0, 0, s.w, s.h), C_MANTLE);
    gfx_frame(&s, NULL, rect(0, 0, s.w, s.h), 0x4A4E6A);
    gfx_round(&s, NULL, rect_wh(13, (s.h - 8) / 2, 8, 8), 4, s_toast_accent);
    i32 n = gfx_text_fit(&font_ui, s_toast_msg, -1, s.w - 44);
    gfx_text(&s, NULL, 30, (s.h - font_ui.height) / 2, &font_ui, s_toast_msg, n, C_TEXT, -1);
    s_toast_until = g_ticks + duration_ticks;
    wm_show(s_toast, 1);
    wm_damage_all(s_toast);
}

void desktop_toast(const char *msg, u32 accent) { desktop_toast_ex(msg, accent, 3 * HZ, 0); }

void desktop_toast_problem(const char *msg) { desktop_toast_ex(msg, C_PEACH, 10 * HZ, 1); }

/* ----------------------------------------------------- PNG screenshot */

static u32 s_crc_tab[256];
static int s_crc_ready;
static int s_shot_busy;
static int s_shot_defer;
static u64 s_shot_flash_until;
static void panel_changed(void);

static void png_crc_init(void)
{
    if (s_crc_ready) {
        return;
    }

    for (u32 i = 0; i < 256; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        s_crc_tab[i] = c;
    }
    s_crc_ready = 1;
}

static u32 png_crc_upd(u32 crc, const u8 *p, usize n)
{
    for (usize i = 0; i < n; i++) {
        crc = s_crc_tab[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc;
}

static void be32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

#define IDAT_CAP (8 * PAGE_SIZE)

typedef struct PngWr {
    FsFile *f;
    int (*write_cb)(void *ctx, const void *buf, u64 n);
    void *write_ctx;
    u64 foff;
    u8 *idat;
    u32 idat_len;
    u32 bitbuf;
    int bitcnt;
    u32 a1, a2;
    int err;
} PngWr;

static void png_write_raw(PngWr *pw, const void *buf, u64 n)
{
    if (pw->err || !n) {
        return;
    }

    if (pw->write_cb) {
        if (pw->write_cb(pw->write_ctx, buf, n) < 0) {
            pw->err = FS_EIO;
        } else {
            pw->foff += n;
        }

        return;
    }

    i64 w = fs_write(pw->f, pw->foff, buf, n);
    if (w != (i64)n) {
        pw->err = w < 0 ? (int)w : FS_EIO;
    } else {
        pw->foff += n;
    }
}

static void png_write_chunk(PngWr *pw, const char tag[4], const u8 *data, u32 len)
{
    u8 hdr[8], tail[4];
    be32(hdr, len);
    memcpy(hdr + 4, tag, 4);
    u32 crc = png_crc_upd(0xFFFFFFFFu, (const u8 *)tag, 4);

    if (len) {
        crc = png_crc_upd(crc, data, len);
    }

    be32(tail, crc ^ 0xFFFFFFFFu);
    png_write_raw(pw, hdr, 8);

    if (len) {
        png_write_raw(pw, data, len);
    }

    png_write_raw(pw, tail, 4);
}

static void png_flush_idat(PngWr *pw)
{
    if (pw->idat_len && !pw->err) {
        png_write_chunk(pw, "IDAT", pw->idat, pw->idat_len);
        pw->idat_len = 0;
    }
}

static void png_emit_byte(PngWr *pw, u8 b)
{
    if (pw->err) {
        return;
    }

    pw->idat[pw->idat_len++] = b;

    if (pw->idat_len == IDAT_CAP) {
        png_flush_idat(pw);
    }
}

static void png_put_bits(PngWr *pw, u32 val, int nbits)
{
    pw->bitbuf |= val << pw->bitcnt;
    pw->bitcnt += nbits;
    while (pw->bitcnt >= 8) {
        png_emit_byte(pw, (u8)(pw->bitbuf & 0xFFu));
        pw->bitbuf >>= 8;
        pw->bitcnt -= 8;
    }
}

static void png_put_huff(PngWr *pw, u32 code, int nbits)
{
    u32 rev = 0;
    for (int i = 0; i < nbits; i++) {
        rev = (rev << 1) | ((code >> i) & 1u);
    }
    png_put_bits(pw, rev, nbits);
}

static void png_emit_lit(PngWr *pw, u8 b)
{
    if (b < 144) {
        png_put_huff(pw, 0x30u + b, 8);
    } else {
        png_put_huff(pw, 0x190u + (u32)(b - 144), 9);
    }
}

static void png_emit_match(PngWr *pw, u32 len, u32 dist)
{
    static const u16 k_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                   31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const u8 k_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                   2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const u16 k_dbase[30] = {1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const u8 k_dextra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    int idx = 28;

    if (len < 258) {
        idx = 0;
        while (idx < 27 && k_base[idx + 1] <= len) {
            idx++;
        }
    }

    u32 sym = 257u + (u32)idx;
    if (sym <= 279) {
        png_put_huff(pw, sym - 256u, 7);
    } else {
        png_put_huff(pw, 0xC0u + (sym - 280u), 8);
    }

    if (k_extra[idx]) {
        png_put_bits(pw, len - k_base[idx], k_extra[idx]);
    }

    int di = 0;
    while (di < 29 && k_dbase[di + 1] <= dist) {
        di++;
    }
    png_put_huff(pw, (u32)di, 5);

    if (k_dextra[di]) {
        png_put_bits(pw, dist - k_dbase[di], k_dextra[di]);
    }
}

static void adler_update(PngWr *pw, const u8 *p, u32 n)
{
    u32 s1 = pw->a1, s2 = pw->a2, i = 0;
    while (i < n) {
        u32 end = i + 2048 < n ? i + 2048 : n;
        for (; i < end; i++) {
            s1 += p[i];
            s2 += s1;
        }
        s1 %= 65521u;
        s2 %= 65521u;
    }
    pw->a1 = s1;
    pw->a2 = s2;
}

/* Encode src (0x00RRGGBB) as a valid 24-bit RGB PNG using Sub filter +
   fixed-Huffman DEFLATE (fast LZ77 hash + RLE dist 1/3/24). Yields every 32 rows. */
static int png_encode_surface(const Surface *src, FsFile *f,
                              int (*write_cb)(void *ctx, const void *buf, u64 n), void *write_ctx,
                              u64 *out_bytes)
{
    static const u8 sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};

    if (!src || !src->px || src->w <= 0 || src->h <= 0 || src->w > 4096) {
        return FS_EINVAL;
    }

    png_crc_init();
    u32 row_bytes = 1u + (u32)src->w * 3u;
    u64 row_pages = (row_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    u8 *row = (u8 *)pages_alloc(row_pages, 0);
    u8 *idat = (u8 *)pages_alloc(IDAT_CAP / PAGE_SIZE, 0);

    u16 *ht = (u16 *)pages_alloc(2, 0); /* 4096-entry LZ77 hash table */
    if (!row || !idat || !ht) {
        if (row) {
            pages_free(row, row_pages);
        }

        if (idat) {
            pages_free(idat, IDAT_CAP / PAGE_SIZE);
        }

        if (ht) {
            pages_free(ht, 2);
        }

        return FS_ENOMEM;
    }

    PngWr pw;
    memset(&pw, 0, sizeof pw);
    pw.f = f;
    pw.write_cb = write_cb;
    pw.write_ctx = write_ctx;
    pw.idat = idat;
    pw.a1 = 1;
    pw.a2 = 0;

    png_write_raw(&pw, sig, 8);
    u8 ihdr[13];
    be32(ihdr + 0, (u32)src->w);
    be32(ihdr + 4, (u32)src->h);
    ihdr[8] = 8;  /* bit depth 8 */
    ihdr[9] = 2;  /* truecolor RGB */
    ihdr[10] = 0; /* deflate */
    ihdr[11] = 0; /* standard filter set */
    ihdr[12] = 0; /* non-interlaced */
    png_write_chunk(&pw, "IHDR", ihdr, 13);

    /* Zlib header (CM=8, CINFO=7, FLEVEL=0, FCHECK=1) + DEFLATE BFINAL=1, BTYPE=01. */
    png_emit_byte(&pw, 0x78);
    png_emit_byte(&pw, 0x01);
    png_put_bits(&pw, 1, 1);
    png_put_bits(&pw, 1, 2);

    for (i32 y = 0; y < src->h && !pw.err; y++) {
        const u32 *px = src->px + (i64)y * src->pitch;
        u8 pr = 0, pg = 0, pb = 0;
        row[0] = 1; /* PNG Sub filter (bpp = 3) */
        u8 *dst = row + 1;
        for (i32 x = 0; x < src->w; x++) {
            u32 v = px[x];
            u8 r = (u8)(v >> 16), g = (u8)(v >> 8), b = (u8)v;
            *dst++ = (u8)(r - pr);
            *dst++ = (u8)(g - pg);
            *dst++ = (u8)(b - pb);
            pr = r;
            pg = g;
            pb = b;
        }
        adler_update(&pw, row, row_bytes);
        png_emit_lit(&pw, row[0]);
        memset(ht, 0xFF, 4096 * sizeof(u16));
        for (u32 i = 1; i < row_bytes && !pw.err;) {
            u32 maxl = row_bytes - i;
            if (maxl > 258) {
                maxl = 258;
            }

            u32 best_l = 0, best_d = 0;

            if (i > 1 && maxl >= 3) {
                u8 prev = row[i - 1];
                u32 l = 0;
                while (l < maxl && row[i + l] == prev) {
                    l++;
                }

                if (l >= 3) {
                    best_l = l;
                    best_d = 1;
                }
            }

            if (i >= 4 && best_l < maxl && maxl >= 3) {
                u32 l = 0;
                while (l < maxl && row[i + l] == row[i + l - 3]) {
                    l++;
                }

                if (l > best_l && l >= 3) {
                    best_l = l;
                    best_d = 3;
                }
            }

            if (i >= 25 && best_l < maxl && maxl >= 3) {
                u32 l = 0;
                while (l < maxl && row[i + l] == row[i + l - 24]) {
                    l++;
                }

                if (l > best_l && l >= 3) {
                    best_l = l;
                    best_d = 24;
                }
            }

            if (maxl >= 3) {
                u32 h = (((u32)row[i] << 5) ^ ((u32)row[i + 1] << 2) ^ (u32)row[i + 2] ^
                         ((u32)row[i] * 7u)) &
                        4095u;
                u32 ref = ht[h];
                ht[h] = (u16)i;

                if (ref < i && best_l < 16) {
                    u32 d = i - ref;
                    if (d <= 32768) {
                        u32 l = 0;
                        while (l < maxl && row[ref + l] == row[i + l]) {
                            l++;
                        }

                        if (l > best_l && l >= 3) {
                            best_l = l;
                            best_d = d;
                        }
                    }
                }
            }

            if (best_l >= 3) {
                png_emit_match(&pw, best_l, best_d);
                i += best_l;
            } else {
                png_emit_lit(&pw, row[i++]);
            }
        }

        if ((y & 31) == 31) {
            sched_yield();
        }
    }

    png_put_huff(&pw, 0, 7); /* End-of-Block symbol 256 */

    if (pw.bitcnt) {
        png_emit_byte(&pw, (u8)(pw.bitbuf & 0xFFu));
    }

    u8 adler[4];
    be32(adler, (pw.a2 << 16) | pw.a1);
    for (int i = 0; i < 4; i++) {
        png_emit_byte(&pw, adler[i]);
    }
    png_flush_idat(&pw);
    png_write_chunk(&pw, "IEND", NULL, 0);

    pages_free(ht, 2);
    pages_free(idat, IDAT_CAP / PAGE_SIZE);
    pages_free(row, row_pages);

    if (out_bytes) {
        *out_bytes = pw.foff;
    }

    return pw.err;
}

/* Snapshot the live WM backbuffer atomically under the BKL into an owned page-backed
   buffer BEFORE opening/truncating any output file or yielding during PNG deflate. */
static int screenshot_snapshot(Surface *out_snap, u64 *out_npages)
{
    const Surface *bb = wm_backbuffer();
    if (!bb || !bb->px || bb->w <= 0 || bb->h <= 0) {
        return FS_EIO;
    }

    u64 bytes = (u64)bb->w * (u64)bb->h * 4ull;
    u64 npages = (bytes + PAGE_SIZE - 1ull) / PAGE_SIZE;

    u32 *copy = (u32 *)pages_alloc(npages, 0);
    if (!copy) {
        return FS_ENOMEM;
    }

    if (bb->pitch == bb->w) {
        memcpy(copy, bb->px, (usize)bytes);
    } else {
        usize row_bytes = (usize)bb->w * 4u;
        for (i32 y = 0; y < bb->h; y++) {
            memcpy(copy + (usize)y * (usize)bb->w, bb->px + (usize)y * (usize)bb->pitch, row_bytes);
        }
    }

    out_snap->px = copy;
    out_snap->w = bb->w;
    out_snap->h = bb->h;
    out_snap->pitch = bb->w;
    *out_npages = npages;
    return FS_OK;
}

int desktop_screenshot_sync(const char *path, char *out_path, usize out_cap, u64 *out_bytes)
{
    if (!g_gui) {
        return FS_ENODEV;
    }

    if (!fs_mounted()) {
        return FS_ENODEV;
    }

    /* Snapshot BEFORE opening/truncating the destination path so a failed GPU readback
       never truncates or deletes an existing file, and disk I/O sleeps never tear pixels. */
    Surface snap;
    u64 npages = 0;

    int sr = screenshot_snapshot(&snap, &npages);
    if (sr != FS_OK) {
        return sr;
    }

    char full[VFS_PATH], rel[VFS_PATH];
    FsFile *f = NULL;
    int r;

    if (path && *path) {
        if (!vfs_full(path, full) || full[0] != 'C' || full[1] != ':' || full[2] != '\\' ||
            !full[3]) {
            pages_free(snap.px, npages);
            return FS_EINVAL;
        }

        kstrlcpy(rel, full + 2, sizeof rel);
        r = fs_open(rel, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &f);
    } else {
        fs_mkdir("\\screenshots");
        u32 yr = 0, mo = 0, dy = 0, wd = 0;
        rtc_date(&yr, &mo, &dy, &wd);
        u32 t = rtc_seconds_today();
        ksnprintf(rel, sizeof rel, "\\screenshots\\shot_%04u%02u%02u_%02u%02u%02u.png", yr, mo, dy,
                  t / 3600, (t / 60) % 60, t % 60);
        r = fs_open(rel, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL, &f);
        for (int n = 1; r == FS_EEXIST && n <= 99; n++) {
            ksnprintf(rel, sizeof rel, "\\screenshots\\shot_%04u%02u%02u_%02u%02u%02u_%02d.png", yr,
                      mo, dy, t / 3600, (t / 60) % 60, t % 60, n);
            r = fs_open(rel, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL, &f);
        }
    }

    if (r != FS_OK) {
        pages_free(snap.px, npages);
        return r;
    }

    u64 bytes = 0;
    r = png_encode_surface(&snap, f, NULL, NULL, &bytes);
    pages_free(snap.px, npages);
    fs_close(f);

    if (r == FS_OK) {
        fs_sync();
    }

    if (out_bytes) {
        *out_bytes = bytes;
    }

    if (out_path && out_cap) {
        ksnprintf(out_path, out_cap, "C:%s", rel);
    }

    return r;
}

int desktop_screenshot_encode(int (*write_cb)(void *ctx, const void *buf, u64 n), void *ctx,
                              u64 *out_bytes)
{
    if (!g_gui || !write_cb) {
        return FS_ENODEV;
    }

    Surface snap;
    u64 npages = 0;

    int sr = screenshot_snapshot(&snap, &npages);
    if (sr != FS_OK) {
        return sr;
    }

    int r = png_encode_surface(&snap, NULL, write_cb, ctx, out_bytes);
    pages_free(snap.px, npages);
    return r;
}

static void shot_worker(void *arg)
{
    (void)arg;
    char saved[128], msg[144];
    u64 bytes = 0;
    int r = desktop_screenshot_sync(NULL, saved, sizeof saved, &bytes);
    s_shot_busy = 0;

    if (r == FS_OK) {
        s_shot_flash_until = g_ticks + HZ;
        panel_changed();
        ksnprintf(msg, sizeof msg, "Saved %s (%llu KB)", saved, (bytes + 1023) / 1024);
        desktop_toast(msg, C_GREEN);
    } else if (r == FS_ENODEV) {
        desktop_toast("Screenshot failed: no writable C: drive", C_RED);
    } else {
        ksnprintf(msg, sizeof msg, "Screenshot failed (error %d)", r);
        desktop_toast(msg, C_RED);
    }

    thread_exit();
}

void desktop_screenshot(void)
{
    if (!g_gui || s_shot_busy) {
        return;
    }

    toast_close();
    s_shot_busy = 1;

    if (!thread_create("shot", shot_worker, NULL, NULL, as_kernel(), 0)) {
        s_shot_busy = 0;
        desktop_toast("Screenshot failed: out of memory", C_RED);
    }
}

/* ---------------------------------------------------------- message box */

#define DLG_PAD     24
#define DLG_LINES   16
#define DLG_LINE_H  (font_mono.height + 3)
#define BTN_W       94
#define BTN_H       30
#define DLG_FOOT_H  54
#define DLG_MAX_BTN 6

typedef struct Dialog {
    int used, done, result, waited, allow_cancel, hw_only;
    Window *w;
    struct Process *owner;
    struct Process *waiter; /* process blocked in gui_msgbox_secure (w->owner stays NULL) */
    const Font *body_font;
    char text[1024];
    struct {
        u16 off, len;
    } line[DLG_LINES];
    int nlines, nbtn, sel, hover, down_btn;
    u64 arm_us; /* hw_only: ignore approvals before this timestamp */
    int id[DLG_MAX_BTN];
    char label[DLG_MAX_BTN][48];
    char mnem[DLG_MAX_BTN];
    Rect btn[DLG_MAX_BTN];
    u32 serial;
    void (*on_done)(int result);
} Dialog;
static Dialog s_dlg[UI_MSGBOXES];
u32 g_ui_dialog_serial;

int desktop_secure_prompt_active(void)
{
    for (int i = 0; i < UI_MSGBOXES; i++) {
        if (s_dlg[i].used && s_dlg[i].hw_only && !s_dlg[i].done) {
            return 1;
        }
    }
    return 0;
}

Window *gui_msgbox_ui(int slot, u32 *serial, UiItemFn item, void *ctx)
{
    const Dialog *d = &s_dlg[slot];
    if (!d->used || !d->w || d->done || d->hw_only) {
        return NULL;
    }

    *serial = d->serial;
    i32 lh = (d->body_font ? d->body_font : &font_ui)->height + 3, cw = wm_client(d->w).w;
    for (int i = 0; item && i < d->nlines; i++) {
        if (d->line[i].len) {
            item(ctx, 't', d->text + d->line[i].off, d->line[i].len,
                 rect_wh(DLG_PAD, DLG_PAD + i * lh, cw - 2 * DLG_PAD, lh));
        }
    }
    for (int i = 0; item && i < d->nbtn; i++) {
        item(ctx, 'b', d->label[i], (i32)kstrlen(d->label[i]), d->btn[i]);
    }
    return d->w;
}

static void dlg_draw(Dialog *d)
{
    Surface s = wm_client(d->w);
    const Font *bf = d->body_font ? d->body_font : &font_ui;
    i32 lh = bf->height + 3;
    i32 foot_y = s.h - DLG_FOOT_H;
    gfx_fill(&s, NULL, rect(0, 0, s.w, foot_y), C_BASE);
    gfx_fill(&s, NULL, rect(0, foot_y, s.w, foot_y + 1), C_SURFACE0);
    gfx_fill(&s, NULL, rect(0, foot_y + 1, s.w, s.h), C_MANTLE);
    for (int i = 0; i < d->nlines; i++) {
        gfx_text(&s, NULL, DLG_PAD, DLG_PAD + i * lh, bf, d->text + d->line[i].off, d->line[i].len,
                 C_TEXT, -1);
    }
    for (int i = 0; i < d->nbtn; i++) {
        int sel = i == d->sel, hov = i == d->hover;
        const Font *f = sel ? &font_ui_bold : &font_ui;
        i32 n = (i32)kstrlen(d->label[i]);
        u32 bg = sel ? (hov ? C_LAVENDER : C_BLUE) : (hov ? C_SURFACE1 : C_SURFACE0);
        gfx_round(&s, NULL, d->btn[i], 8, bg);

        if (!sel) {
            gfx_round_frame(&s, NULL, d->btn[i], 8, hov ? C_SURFACE2 : C_SURFACE1);
        }

        gfx_text(&s, NULL, (d->btn[i].x0 + d->btn[i].x1 - gfx_text_w(f, d->label[i], n)) / 2,
                 (d->btn[i].y0 + d->btn[i].y1 - f->height) / 2, f, d->label[i], n,
                 sel ? C_CRUST : C_TEXT, -1);
    }
    wm_damage_all(d->w);
}

static void dlg_finish(Dialog *d, int result)
{
    void (*cb)(int) = d->on_done;
    d->on_done = NULL;
    Window *w = d->w;
    d->w = NULL;
    d->result = result;
    d->done = 1;

    if (w && w->used) {
        wm_destroy(w);
    }

    if (d->waited) {
        sched_wake(d);
    } else {
        d->used = 0;

        if (cb) {
            cb(result);
        }
    }
}

static void dlg_event(Window *w, const WmEvent *e)
{
    Dialog *d = w->user;
    int hit = -1, cancel = d->allow_cancel;
    for (int i = 0; i < d->nbtn; i++) {
        if ((e->type == WE_MOUSE_MOVE || e->type == WE_MOUSE_DOWN || e->type == WE_MOUSE_UP) &&
            rect_has(d->btn[i], e->x, e->y)) {
            hit = i;
        }

        if (d->id[i] == IDCANCEL) {
            cancel = 1;
        }
    }
    switch (e->type) {
    case WE_MOUSE_MOVE:
    case WE_MOUSE_LEAVE:
        if (e->type == WE_MOUSE_LEAVE) {
            d->down_btn = -1;
        }

        if (hit != d->hover) {
            d->hover = hit;
            dlg_draw(d);
        }

        break;
    case WE_MOUSE_DOWN:
        if (e->button != 0) {
            break;
        }

        if (d->hw_only) {
            if (e->injected || dev_injected_within(HZ)) {
                d->down_btn = -1;
                break;
            }

            if (hit >= 0 && d->id[hit] != IDCANCEL && time_us() < d->arm_us) {
                d->down_btn = -1;
                break;
            }
        }

        d->down_btn = hit;
        break;
    case WE_MOUSE_UP:
        if (e->button != 0) {
            break;
        }

        if (d->hw_only) {
            int down = d->down_btn;
            d->down_btn = -1;

            if (e->injected || dev_injected_within(HZ)) {
                break;
            }

            if (hit < 0 || hit != down) {
                break;
            }

            if (d->id[hit] != IDCANCEL && time_us() < d->arm_us) {
                break;
            }

            dlg_finish(d, d->id[hit]);
            break;
        }

        d->down_btn = -1;

        if (hit >= 0) {
            dlg_finish(d, d->id[hit]);
        }

        break;
    case WE_KEY:
        if (!e->down) {
            break;
        }

        if (e->vk == 0x1B) { /* Esc = Cancel, or OK when that is the only choice */
            if (cancel) {
                dlg_finish(d, IDCANCEL);
            } else if (d->nbtn == 1) {
                dlg_finish(d, d->id[0]);
            }

            break;
        }

        if (d->hw_only && (e->injected || dev_injected_within(HZ))) {
            break;
        }

        if (e->vk == 0x0D || e->vk == 0x20) {
            if (d->hw_only && d->id[d->sel] != IDCANCEL && time_us() < d->arm_us) {
                break;
            }

            dlg_finish(d, d->id[d->sel]);
        } else if (e->vk == 0x09 || e->vk == 0x27 || e->vk == 0x25) {
            d->sel = (d->sel + (e->vk == 0x25 ? d->nbtn - 1 : 1)) % d->nbtn;
            dlg_draw(d);
        } else if (!d->hw_only) {
            for (int i = 0; i < d->nbtn; i++) { /* mnemonic or first letter of a button */
                if (e->ch && d->mnem[i] && (e->ch | 0x20) == (d->mnem[i] | 0x20)) {
                    dlg_finish(d, d->id[i]);
                    break;
                }
            }
        }

        break;
    case WE_CLOSE:
        if (cancel) {
            dlg_finish(d, IDCANCEL);
        } else if (d->nbtn == 1) {
            dlg_finish(d, d->id[0]);
        }

        break;
    case WE_DESTROY: /* destroyed from outside: its process died */
        d->w = NULL;

        if (!d->done) {
            d->used = 0;
        }

        break;
    }
}

static u32 s_rec_pid;
static u32 s_rec_autostart_pid;
static u64 s_rec_autostart_us;
static int s_rec_launching;
static int s_rec_stop_requested;
extern void win32_capture_request_stop(int immediate);

void desktop_proc_exit(struct Process *p)
{
    if (!p) {
        return;
    }

    if (s_rec_pid && p->pid == s_rec_pid) {
        s_rec_pid = 0;
    }

    if (s_rec_autostart_pid && p->pid == s_rec_autostart_pid) {
        s_rec_autostart_pid = 0;
        s_rec_autostart_us = 0;
    }

    for (int i = 0; i < UI_MSGBOXES; i++) {
        Dialog *d = &s_dlg[i];
        if (!d->used || (d->owner != p && d->waiter != p)) {
            continue;
        }

        Window *w = d->w;
        d->w = NULL;
        d->result = IDCANCEL;
        d->done = 1;
        d->used = 0;

        if (d->waited) {
            sched_wake(d);
        }

        if (w && w->used) {
            wm_destroy(w);
        }
    }
}

static void dlg_copy_label(char *dst, usize cap, const char *src, char *mnem_out)
{
    usize o = 0;
    char m = 0;
    for (usize i = 0; src && src[i] && src[i] != '\n' && o + 1 < cap; i++) {
        if (src[i] == '&') {
            if (src[i + 1] == '&') {
                dst[o++] = '&';
                i++;
            } else if (src[i + 1] && src[i + 1] != '\n') {
                if (!m) {
                    m = src[i + 1];
                }
            }

            continue;
        }

        dst[o++] = src[i];
    }
    dst[o] = 0;

    if (!m && o > 0) {
        m = dst[0];
    }

    if (mnem_out) {
        *mnem_out = m;
    }
}

static int dlg_open_ex_cb(const char *title, const char *text, const int *ids,
                          const char *const *labels, int nbtn, int default_id, int allow_cancel,
                          struct Process *owner, int wait, void (*on_done)(int result), int hw_only,
                          struct Process *waiter)
{
    if (nbtn < 1) {
        nbtn = 1;
    }

    if (nbtn > DLG_MAX_BTN) {
        nbtn = DLG_MAX_BTN;
    }

    Dialog *d = NULL;
    for (int i = 0; i < UI_MSGBOXES && !d; i++) {
        if (!s_dlg[i].used) {
            d = &s_dlg[i];
        }
    }

    if (!g_gui) { /* no desktop: fail closed on secure prompts */
        if (hw_only) {
            return IDCANCEL;
        }

        kprintf("[%s] %s\n", title, text);
        return ids[0];
    }

    if (!d) {
        kprintf("desktop: dialog table full (4); [%s] %s\n", title, text);
        return hw_only ? IDCANCEL : 0;
    }

    memset(d, 0, sizeof *d);
    d->used = 1;
    d->serial = ++g_ui_dialog_serial;
    d->owner = hw_only ? NULL : owner;
    d->waiter = waiter;
    d->hw_only = hw_only;
    d->waited = wait;
    d->allow_cancel = allow_cancel;
    d->on_done = on_done;
    d->hover = -1;
    d->down_btn = -1;
    d->arm_us = hw_only ? (time_us() + 700000ull) : 0ull;
    d->nbtn = nbtn;
    d->sel = 0;
    for (int i = 0; i < nbtn; i++) {
        d->id[i] = ids[i];
        dlg_copy_label(d->label[i], sizeof d->label[i], labels[i], &d->mnem[i]);

        if (default_id && ids[i] == default_id) {
            d->sel = i;
        }
    }
    /* Lines: split at '\n', word-wrapped at 64 columns; tabs and CRs become spaces. */
    usize len = kstrlcpy(d->text, text, sizeof d->text);
    int aligned = 0;
    for (usize i = 0; i < len; i++) {
        if (d->text[i] == '\t' || d->text[i] == '\r') {
            d->text[i] = ' ';
        }

        if (i + 2 < len && d->text[i] == ' ' && d->text[i + 1] == ' ' && d->text[i + 2] == ' ') {
            aligned = 1;
        }
    }
    d->body_font = aligned ? &font_mono : &font_ui;
    i32 maxpx = 0;
    for (usize i = 0; d->nlines < DLG_LINES;) {
        usize s = i, last_sp = 0;
        while (d->text[i] && d->text[i] != '\n' && i - s < 64) {
            if (d->text[i] == ' ') {
                last_sp = i;
            }

            i++;
        }
        usize e = i;

        if (d->text[i] && d->text[i] != '\n' && last_sp > s) {
            e = last_sp;
            i = last_sp + 1;
        }

        d->line[d->nlines].off = (u16)s;
        d->line[d->nlines].len = (u16)(e - s);

        i32 px = gfx_text_w(d->body_font, d->text + s, (i32)(e - s));
        if (px > maxpx) {
            maxpx = px;
        }

        d->nlines++;

        if (!d->text[i]) {
            break;
        }

        if (d->text[i] == '\n') {
            i++;
        }
    }
    i32 btn_ws[DLG_MAX_BTN], bw = 0;
    for (int i = 0; i < d->nbtn; i++) {
        i32 w = gfx_text_w(&font_ui_bold, d->label[i], -1) + 28;
        if (w < BTN_W) {
            w = BTN_W;
        }

        btn_ws[i] = w;
        bw += w + (i ? 12 : 0);
    }

    i32 cw = maxpx, tw = gfx_text_w(&font_ui_bold, title, -1) + 110;
    if (cw < bw) {
        cw = bw;
    }

    if (cw < tw) {
        cw = tw;
    }

    if (cw < 260) {
        cw = 260;
    }

    cw += 2 * DLG_PAD;
    i32 ch = DLG_PAD + d->nlines * (d->body_font->height + 3) + 18 + DLG_FOOT_H;
    i32 bx = (cw - bw) / 2;
    i32 by = ch - DLG_FOOT_H + (DLG_FOOT_H - BTN_H) / 2;
    for (int i = 0; i < d->nbtn; i++) {
        d->btn[i] = rect_wh(bx, by, btn_ws[i], BTN_H);
        bx += btn_ws[i] + 12;
    }

    if (hw_only) {
        wm_set_clip(NULL);
    }

    u32 wflags = hw_only ? (WF_DECOR | WF_TOPMOST | WF_SYSTEM_PANEL) : WF_DECOR;

    d->w = wm_create(title, (g_scr_w - cw) / 2, (g_scr_h - ch) / 2 - 20, cw, ch, wflags, dlg_event,
                     d, d->owner);
    if (!d->w) {
        d->used = 0;
        kprintf("desktop: dialog window failed; [%s] %s\n", title, text);
        return hw_only ? IDCANCEL : 0;
    }

    dlg_draw(d);
    wm_show(d->w, 1);
    wm_focus(d->w);

    if (!wait) {
        return 0;
    }

    while (!d->done) {
        sched_block(d, 0); /* does not return if the process is killed */
    }
    int r = d->result;
    d->used = 0;
    return r;
}

static int dlg_open_ex(const char *title, const char *text, const int *ids,
                       const char *const *labels, int nbtn, int default_id, int allow_cancel,
                       struct Process *owner, int wait)
{
    return dlg_open_ex_cb(title, text, ids, labels, nbtn, default_id, allow_cancel, owner, wait,
                          NULL, 0, NULL);
}

int gui_msgbox_secure(const char *title, const char *text, const int *ids,
                      const char *const *labels, int nbtn, int default_id, struct Process *waiter)
{
    return dlg_open_ex_cb(title, text, ids, labels, nbtn, default_id, 1, NULL, 1, NULL, 1, waiter);
}

static int dlg_open(const char *title, const char *text, u32 type, struct Process *owner, int wait)
{
    static const struct {
        int n;
        int id[3];
        const char *label[3];
    } kinds[4] = {{1, {IDOK}, {"OK"}},
                  {2, {IDOK, IDCANCEL}, {"OK", "Cancel"}},
                  {3, {IDYES, IDNO, IDCANCEL}, {"Yes", "No", "Cancel"}},
                  {2, {IDYES, IDNO}, {"Yes", "No"}}};
    int kind = type == 1 ? 1 : type == 3 ? 2 : type == 4 ? 3 : 0;
    return dlg_open_ex(title, text, kinds[kind].id, kinds[kind].label, kinds[kind].n, 0,
                       kind == 1 || kind == 2, owner, wait);
}

int gui_msgbox(const char *title, const char *text, u32 type, struct Process *owner)
{
    return dlg_open(title, text, type, owner, 1);
}

int gui_msgbox_ex(const char *title, const char *text, const int *ids, const char *const *labels,
                  int nbtn, int default_id, int allow_cancel, struct Process *owner)
{
    return dlg_open_ex(title, text, ids, labels, nbtn, default_id, allow_cancel, owner, 1);
}

void gui_about(void)
{
    char text[256];
    ksnprintf(text, sizeof text,
              "PetraOS " PETRA_VERSION " (Build %s)\n%s\n\nA minimalist operating system that "
              "runs\nWindows PE32+ programs. No bloat.\n\n"
              "Display   %dx%d\nMemory    %llu MB, %llu MB free\nPrograms  %u files on disk",
              g_petra_build, g_petra_build_date, g_scr_w, g_scr_h, mm_total_pages() / 256,
              mm_free_pages() / 256, g_boot.nfiles);
    dlg_open("About PetraOS", text, 0, NULL, 0);
}

/* ----------------------------------------------------------------- menu */

#define MENU_W        264
#define MENU_SEARCH_H 50
#define MENU_FOOT_H   42
#define MENU_ITEM_H   30
#define MENU_PAD      6
#define MENU_MAX      64 /* configured/discovered apps + system tail items */
#define MENU_SYS_TAIL 6  /* Petra AI, Settings, System Diag, About PetraOS, Restart, Shut down */
enum { ACT_TERMINAL, ACT_RUN, ACT_FILE, ACT_DIAG, ACT_ABOUT, ACT_REBOOT, ACT_SHUTDOWN };

typedef struct MenuItem {
    char label[40];
    char path[VFS_PATH];
    char args[128];
    int action, sep;
    u32 color;
    i32 y;
    u8 is_footer;
} MenuItem;

static Window *s_menu;
static MenuItem s_item[MENU_MAX];
static MenuItem s_menu_flt[MENU_MAX];
static int s_nitems, s_menu_nflt, s_menu_sel, s_menu_injected, s_menu_cfg_boot_kick;
static int s_menu_foot_idx[3]; /* 0=Settings, 1=Restart, 2=Shut down */
static int s_menu_foot_hover = -1;
static Rect s_menu_foot_r[3];
static char s_menu_q[64];
static usize s_menu_qlen;
static i32 s_menu_scroll, s_menu_max_scroll;
static void pal_push_term_cmd(const char *cmd, int injected);
static int pal_ci_has(const char *hay, const char *needle);
static const char *pal_file_icon(const char *path);
static void desktop_open_file(const char *path, const char *dir_hint, const char *title,
                              int injected);
static void status_pop_close(void);

static void menu_add_ex(const char *label, const char *path, const char *args, int action, int sep,
                        u32 color, u8 is_footer, i32 *y)
{
    if (s_nitems >= (int)ARRAY_LEN(s_item)) {
        return;
    }

    if (!is_footer && sep) {
        *y += 9;
    }

    MenuItem *it = &s_item[s_nitems++];
    kstrlcpy(it->label, label, sizeof it->label);
    kstrlcpy(it->path, path, sizeof it->path);
    kstrlcpy(it->args, args, sizeof it->args);
    it->action = action;
    it->sep = is_footer ? 0 : sep;
    it->color = color;
    it->y = is_footer ? 0 : *y;
    it->is_footer = is_footer;

    if (!is_footer) {
        *y += MENU_ITEM_H;
    }
}

static void menu_add(const char *label, const char *path, const char *args, int action, int sep,
                     u32 color, i32 *y)
{
    menu_add_ex(label, path, args, action, sep, color, 0, y);
}

#include "desktop_menu.inl"

static void menu_recalc_scroll(Window *w)
{
    if (!w) {
        return;
    }

    i32 view_h = wm_client(w).h - MENU_SEARCH_H - MENU_FOOT_H;
    i32 content_h = 2 * MENU_PAD;

    if (s_menu_qlen > 0) {
        content_h += s_menu_nflt * MENU_ITEM_H;
    } else {
        i32 max_y = MENU_SEARCH_H + MENU_PAD;
        for (int i = 0; i < s_nitems; i++) {
            if (!s_item[i].is_footer && s_item[i].y + MENU_ITEM_H > max_y) {
                max_y = s_item[i].y + MENU_ITEM_H;
            }
        }
        content_h = (max_y - MENU_SEARCH_H) + MENU_PAD;
    }

    s_menu_max_scroll = content_h > view_h ? content_h - view_h : 0;
    if (s_menu_scroll > s_menu_max_scroll) {
        s_menu_scroll = s_menu_max_scroll;
    }

    if (s_menu_scroll < 0) {
        s_menu_scroll = 0;
    }
}

static void menu_filter_rebuild(void)
{
    s_menu_nflt = 0;

    if (s_menu_qlen == 0) {
        s_menu_sel = -1;
        s_menu_scroll = 0;
        menu_recalc_scroll(s_menu);
        return;
    }

    i32 y = MENU_SEARCH_H + MENU_PAD;
    for (int i = 0; i < s_nitems && s_menu_nflt < MENU_MAX; i++) {
        if (!pal_ci_has(s_item[i].label, s_menu_q)) {
            continue;
        }

        MenuItem *dst = &s_menu_flt[s_menu_nflt++];
        *dst = s_item[i];
        dst->sep = 0;
        dst->is_footer = 0;
        dst->y = y;
        y += MENU_ITEM_H;
    }

    if (s_menu_qlen >= 2 && fs_mounted()) {
        static const char *const k_dirs[] = {"C:\\", "C:\\Home\\Desktop\\", "C:\\Home\\Documents\\",
                                             "C:\\Home\\Downloads\\"};
        int fadded = 0;
        for (usize d = 0; d < ARRAY_LEN(k_dirs) && fadded < 6 && s_menu_nflt < MENU_MAX; d++) {
            u64 cookie = 0;
            FsStat st;
            int checked = 0;
            while (checked++ < 64 && fadded < 6 && s_menu_nflt < MENU_MAX &&
                   vfs_readdir(k_dirs[d], &cookie, &st) > 0) {
                if ((st.attr & FS_ATTR_DIR) || !pal_ci_has(st.name, s_menu_q)) {
                    continue;
                }

                MenuItem *dst = &s_menu_flt[s_menu_nflt++];
                memset(dst, 0, sizeof *dst);
                kstrlcpy(dst->label, st.name, sizeof dst->label);
                ksnprintf(dst->path, sizeof dst->path, "%s%s", k_dirs[d], st.name);
                kstrlcpy(dst->args, k_dirs[d], sizeof dst->args);
                dst->action = ACT_FILE;
                dst->color = C_SUBTEXT;
                dst->y = y;
                y += MENU_ITEM_H;
                fadded++;
            }
        }
    }

    s_menu_sel = s_menu_nflt > 0 ? 0 : -1;
    s_menu_scroll = 0;
    menu_recalc_scroll(s_menu);
}

static void menu_draw(void)
{
    if (!s_menu) {
        return;
    }

    Surface s = wm_client(s_menu);
    i32 W = s.w, H = s.h;
    gfx_vgrad(&s, NULL, rect(0, 0, W, H), 0x1E2030, C_MANTLE);
    gfx_frame(&s, NULL, rect(0, 0, W, H), 0x4A4E6A);

    /* Top search input box */
    Rect sb = rect(12, 12, W - 12, 42);
    gfx_round(&s, NULL, sb, 7, 0x141522);
    gfx_round_frame(&s, NULL, sb, 7, s_menu_qlen > 0 ? C_BLUE : 0x343750);
    gfx_ellipse(&s, NULL, rect_wh(sb.x0 + 10, sb.y0 + 9, 10, 10), 0, 0, C_OVERLAY1, 1);
    gfx_line(&s, NULL, sb.x0 + 19, sb.y0 + 18, sb.x0 + 22, sb.y0 + 21, 1, C_OVERLAY1);

    i32 qx = sb.x0 + 29;
    i32 qy = (sb.y0 + sb.y1 - font_ui.height) / 2;
    i32 qmax = sb.x1 - 10 - qx;

    if (s_menu_qlen > 0) {
        const char *q = s_menu_q;
        while (*q && gfx_text_w(&font_ui, q, -1) > qmax - 4) {
            q++;
        }

        i32 end_x = gfx_text(&s, NULL, qx, qy, &font_ui, q, -1, C_TEXT, -1);
        gfx_fill(&s, NULL, rect(end_x + 1, qy + 2, end_x + 3, qy + font_ui.height - 2), C_BLUE);
    } else {
        i32 n = gfx_text_fit(&font_ui, "Search programs and files", -1, qmax);
        gfx_text(&s, NULL, qx, qy, &font_ui, "Search programs and files", n, C_OVERLAY0, -1);
    }

    /* Scrollable list between search box and footer */
    i32 list_y0 = MENU_SEARCH_H;
    i32 list_y1 = H - MENU_FOOT_H;
    Surface list = gfx_sub(&s, rect(1, list_y0, W - 1, list_y1));
    i32 sb_pad = s_menu_max_scroll > 0 ? 7 : 0;

    int filtering = s_menu_qlen > 0;
    const MenuItem *arr = filtering ? s_menu_flt : s_item;
    int cnt = filtering ? s_menu_nflt : s_nitems;

    if (filtering && cnt == 0) {
        gfx_text(&list, NULL, 18, 16, &font_ui, "No matches", 10, C_OVERLAY1, -1);
    }

    for (int i = 0; i < cnt; i++) {
        if (!filtering && arr[i].is_footer) {
            continue;
        }

        i32 ly = arr[i].y - s_menu_scroll - list_y0;
        if (ly + MENU_ITEM_H <= 0 || ly - 6 >= list.h) {
            continue;
        }

        int sel = (i == s_menu_sel);
        int danger = (arr[i].action == ACT_SHUTDOWN || arr[i].action == ACT_REBOOT);

        if (arr[i].sep) {
            gfx_fill(&list, NULL, rect(14, ly - 5, list.w - 14 - sb_pad, ly - 4), C_SURFACE0);
        }

        if (sel) {
            Rect hi = rect(8, ly + 1, list.w - 8 - sb_pad, ly + MENU_ITEM_H - 1);
            gfx_round(&list, NULL, hi, 7, danger ? 0x35202B : C_SURFACE0);
            gfx_round(&list, NULL, rect(hi.x0 + 2, hi.y0 + 6, hi.x0 + 5, hi.y1 - 6), 1,
                      arr[i].color);
        }

        const char *icon_name =
            (arr[i].action == ACT_FILE) ? pal_file_icon(arr[i].path) : arr[i].label;
        draw_app_icon(&list, 19, ly + (MENU_ITEM_H - 12) / 2, icon_name, arr[i].color);
        i32 text_avail = list.w - 42 - 10 - sb_pad;
        i32 n = gfx_text_fit(&font_ui, arr[i].label, -1, text_avail > 0 ? text_avail : 0);
        gfx_text(&list, NULL, 42, ly + (MENU_ITEM_H - font_ui.height) / 2, &font_ui, arr[i].label,
                 n, sel ? (danger ? C_RED : C_TEXT) : 0xBAC2DE, -1);
    }

    if (s_menu_max_scroll > 0 && list.h > 28) {
        i32 track_y0 = 4, track_y1 = list.h - 4, track_h = track_y1 - track_y0;
        i32 content_tot = list.h + s_menu_max_scroll;

        i32 th = (i32)((u64)track_h * (u64)list.h / (u64)content_tot);
        if (th < 22) {
            th = 22;
        }

        if (th > track_h) {
            th = track_h;
        }

        i32 ty =
            track_y0 + (i32)((u64)(track_h - th) * (u64)s_menu_scroll / (u64)s_menu_max_scroll);
        gfx_round(&list, NULL, rect(list.w - 6, track_y0, list.w - 2, track_y1), 2, 0x161724);
        gfx_round(&list, NULL, rect(list.w - 6, ty, list.w - 2, ty + th), 2, C_SURFACE2);
    }

    /* Fixed bottom footer: Settings (left) | Restart | Shut down (right) */
    i32 fy = H - MENU_FOOT_H;
    gfx_fill(&s, NULL, rect(12, fy, W - 12, fy + 1), C_SURFACE0);
    i32 fby0 = fy + 7, fby1 = H - 7;
    i32 fty = (fby0 + fby1 - font_ui.height) / 2;

    const char *flbl[3] = {"Settings", "Restart", "Shut down"};
    i32 fw[3];
    for (int f = 0; f < 3; f++) {
        fw[f] = gfx_text_w(&font_ui, flbl[f], -1) + 14;
    }

    s_menu_foot_r[0] = rect(10, fby0, 10 + fw[0], fby1);
    s_menu_foot_r[2] = rect(W - 10 - fw[2], fby0, W - 10, fby1);
    s_menu_foot_r[1] = rect(s_menu_foot_r[2].x0 - 4 - fw[1], fby0, s_menu_foot_r[2].x0 - 4, fby1);

    for (int f = 0; f < 3; f++) {
        int sel = (s_menu_foot_hover == f) ||
                  (!filtering && s_menu_sel >= 0 && s_menu_sel == s_menu_foot_idx[f]);
        if (sel) {
            gfx_round(&s, NULL, s_menu_foot_r[f], 6, f > 0 ? 0x35202B : C_SURFACE0);
        }

        u32 tc = sel ? (f == 2 ? C_RED : f == 1 ? C_PEACH : C_TEXT) : C_SUBTEXT;
        gfx_text(&s, NULL, s_menu_foot_r[f].x0 + 7, fty, &font_ui, flbl[f], -1, tc, -1);
    }

    wm_damage_all(s_menu);
}

static void menu_close(void)
{
    if (s_menu) {
        wm_destroy(s_menu);
    }
}

static void menu_activate_item(const MenuItem *it, int injected)
{
    int action = it->action;
    int was_injected = (injected || s_menu_injected || dev_injected_within(2 * HZ)) ? 1 : 0;
    char label[40], path[VFS_PATH], args[128];
    kstrlcpy(label, it->label, sizeof label);
    kstrlcpy(path, it->path, sizeof path);
    kstrlcpy(args, it->args, sizeof args);
    menu_close();
    switch (action) {
    case ACT_TERMINAL: desktop_open_terminal(); break;
    case ACT_RUN: menu_launch_app(path, args, label, was_injected); break;
    case ACT_FILE: desktop_open_file(path, args, label, was_injected); break;
    case ACT_DIAG: pal_push_term_cmd("diag", was_injected); break;
    case ACT_ABOUT: gui_about(); break;
    case ACT_REBOOT:
    case ACT_SHUTDOWN:
        /* A click or key that a Dev Mode client injected may have chosen this (dev.c). */
        if (!dev_allow_hw() && was_injected) {
            kprintf("dev: blocked: restart/shut down from menu triggered by remote input "
                    "(choose it again locally, or 'dev on --allow-hw')\n");
            break;
        }

        fs_sync(); /* file data and metadata still held back reach the volume */

        if (action == ACT_REBOOT) {
            acpi_reboot();
        } else {
            acpi_shutdown();
        }

        break;
    }
}

static int menu_hit_footer_slot(i32 mx, i32 my)
{
    for (int f = 0; f < 3; f++) {
        if (rect_has(s_menu_foot_r[f], mx, my)) {
            return f;
        }
    }
    return -1;
}

static int menu_hit_list(Window *w, i32 mx, i32 my)
{
    Surface cl = wm_client(w);
    if (mx < 0 || mx >= cl.w || my < MENU_SEARCH_H || my >= cl.h - MENU_FOOT_H) {
        return -1;
    }

    i32 vy = my + s_menu_scroll;

    if (s_menu_qlen > 0) {
        for (int i = 0; i < s_menu_nflt; i++) {
            if (vy >= s_menu_flt[i].y && vy < s_menu_flt[i].y + MENU_ITEM_H) {
                return i;
            }
        }
        return -1;
    }

    for (int i = 0; i < s_nitems; i++) {
        if (!s_item[i].is_footer && vy >= s_item[i].y && vy < s_item[i].y + MENU_ITEM_H) {
            return i;
        }
    }
    return -1;
}

static void menu_ensure_visible(Window *w, int idx)
{
    if (s_menu_max_scroll <= 0) {
        return;
    }

    const MenuItem *arr = s_menu_qlen > 0 ? s_menu_flt : s_item;

    int cnt = s_menu_qlen > 0 ? s_menu_nflt : s_nitems;
    if (idx < 0 || idx >= cnt || (!s_menu_qlen && arr[idx].is_footer)) {
        return;
    }

    i32 list_h = wm_client(w).h - MENU_SEARCH_H - MENU_FOOT_H;
    i32 top = arr[idx].y - MENU_SEARCH_H - MENU_PAD;
    i32 bot = arr[idx].y - MENU_SEARCH_H + MENU_ITEM_H + MENU_PAD - list_h;

    if (s_menu_scroll > top) {
        s_menu_scroll = top;
    }

    if (s_menu_scroll < bot) {
        s_menu_scroll = bot;
    }

    if (s_menu_scroll < 0) {
        s_menu_scroll = 0;
    }

    if (s_menu_scroll > s_menu_max_scroll) {
        s_menu_scroll = s_menu_max_scroll;
    }
}

static void menu_event(Window *w, const WmEvent *e)
{
    if (e->injected && (e->type == WE_MOUSE_MOVE || e->type == WE_MOUSE_DOWN ||
                        e->type == WE_MOUSE_UP || e->type == WE_KEY)) {
        s_menu_injected = 1;
    }

    int fslot = menu_hit_footer_slot(e->x, e->y);
    int fhit = fslot >= 0 ? s_menu_foot_idx[fslot] : -1;
    int lhit = menu_hit_list(w, e->x, e->y);
    switch (e->type) {
    case WE_MOUSE_LEAVE:
        if (s_menu_foot_hover != -1 || (s_menu_qlen == 0 && s_menu_sel != -1)) {
            s_menu_foot_hover = -1;

            if (s_menu_qlen == 0) {
                s_menu_sel = -1;
            }

            menu_draw();
        }

        break;
    case WE_MOUSE_MOVE: {
        int changed = 0;

        if (fslot != s_menu_foot_hover) {
            s_menu_foot_hover = fslot;
            changed = 1;
        }

        if (s_menu_qlen > 0) {
            if (lhit >= 0 && lhit != s_menu_sel) {
                s_menu_sel = lhit;
                changed = 1;
            }
        } else {
            int hit = fhit >= 0 ? fhit : lhit;
            if (hit != s_menu_sel) {
                s_menu_sel = hit;
                changed = 1;
            }
        }

        if (changed) {
            menu_draw();
        }

        break;
    }
    case WE_MOUSE_WHEEL:
        if (s_menu_max_scroll > 0) {
            i32 next = s_menu_scroll - e->button * MENU_ITEM_H;
            if (next < 0) {
                next = 0;
            }

            if (next > s_menu_max_scroll) {
                next = s_menu_max_scroll;
            }

            if (next != s_menu_scroll) {
                s_menu_scroll = next;

                int nhit = menu_hit_list(w, e->x, e->y);
                if (s_menu_qlen == 0 || nhit >= 0) {
                    s_menu_sel = nhit;
                }

                menu_draw();
            }
        }

        break;
    case WE_MOUSE_UP:
        if (e->button != 0) {
            break;
        }

        if (fhit >= 0 && fhit < s_nitems) {
            menu_activate_item(&s_item[fhit], e->injected);
        } else if (lhit >= 0) {
            const MenuItem *arr = s_menu_qlen > 0 ? s_menu_flt : s_item;

            int cnt = s_menu_qlen > 0 ? s_menu_nflt : s_nitems;
            if (lhit < cnt) {
                menu_activate_item(&arr[lhit], e->injected);
            }
        }

        break;
    case WE_KEY: {
        if (!e->down) {
            break;
        }

        int cnt = s_menu_qlen > 0 ? s_menu_nflt : s_nitems;

        if (e->vk == VK_ESCAPE) {
            if (s_menu_qlen > 0) {
                s_menu_q[0] = 0;
                s_menu_qlen = 0;
                menu_filter_rebuild();
                menu_draw();
            } else {
                menu_close();
            }
        } else if (e->vk == VK_RETURN && s_menu_sel >= 0 && s_menu_sel < cnt) {
            const MenuItem *arr = s_menu_qlen > 0 ? s_menu_flt : s_item;
            menu_activate_item(&arr[s_menu_sel], e->injected);
        } else if (e->vk == VK_BACK) {
            if (s_menu_qlen > 0) {
                if (e->mods & MOD_CTRL) {
                    while (s_menu_qlen > 0 && s_menu_q[s_menu_qlen - 1] == ' ') {
                        s_menu_qlen--;
                    }
                    while (s_menu_qlen > 0 && s_menu_q[s_menu_qlen - 1] != ' ') {
                        s_menu_qlen--;
                    }
                    s_menu_q[s_menu_qlen] = 0;
                } else {
                    s_menu_q[--s_menu_qlen] = 0;
                }

                menu_filter_rebuild();
                menu_draw();
            }
        } else if ((e->vk == VK_DOWN || e->vk == VK_UP) && cnt > 0) {
            s_menu_sel = s_menu_sel < 0 ? 0 : (s_menu_sel + (e->vk == VK_DOWN ? 1 : cnt - 1)) % cnt;
            menu_ensure_visible(w, s_menu_sel);
            menu_draw();
        } else if (e->vk == 0x21 && cnt > 0) {
            s_menu_sel = s_menu_sel < 5 ? 0 : s_menu_sel - 5;
            menu_ensure_visible(w, s_menu_sel);
            menu_draw();
        } else if (e->vk == 0x22 && cnt > 0) {
            s_menu_sel = s_menu_sel < 0 ? 0 : s_menu_sel + 5;
            if (s_menu_sel >= cnt) {
                s_menu_sel = cnt - 1;
            }

            menu_ensure_visible(w, s_menu_sel);
            menu_draw();
        } else if (e->vk == 0x24 && cnt > 0) {
            s_menu_sel = 0;
            menu_ensure_visible(w, s_menu_sel);
            menu_draw();
        } else if (e->vk == 0x23 && cnt > 0) {
            s_menu_sel = cnt - 1;
            menu_ensure_visible(w, s_menu_sel);
            menu_draw();
        } else if (!(e->mods & (MOD_CTRL | MOD_ALT)) && e->ch >= 0x20 && e->ch < 0x7F &&
                   s_menu_qlen + 1 < sizeof s_menu_q) {
            s_menu_q[s_menu_qlen++] = (char)e->ch;
            s_menu_q[s_menu_qlen] = 0;
            menu_filter_rebuild();
            menu_draw();
        }

        break;
    }
    case WE_FOCUS:
        if (!e->down) {
            menu_close(); /* clicked elsewhere */
        }

        break;
    case WE_DESTROY:
        s_menu = NULL;
        s_menu_injected = 0;
        s_menu_foot_hover = -1;
        s_menu_q[0] = 0;
        s_menu_qlen = 0;
        s_menu_nflt = 0;
        s_menu_scroll = 0;
        s_menu_max_scroll = 0;
        panel_changed();
        break;
    }
}

/* Name in the menu of a GUI program of the boot volume ("CLOCK.EXE" -> "Clock"); 0 = not in the
 * menu. */
static int menu_boot_app_label(const char *name, char *label, usize cap)
{
    usize n = kstrlen(name);
    if (n < 5 || kstricmp(name + n - 4, ".exe") ||
        pe_subsystem(name) != IMAGE_SUBSYSTEM_WINDOWS_GUI) {
        return 0;
    }

    if (kstricmp(name, "settings.exe") == 0 || kstricmp(name, "chat.exe") == 0 ||
        kstricmp(name, "installer.exe") == 0) {
        return 0;
    }

    kstrlcpy(label, name, n - 3 < cap ? n - 3 : cap);
    for (char *c = label; *c; c++) {
        *c = (char)((*c >= 'A' && *c <= 'Z') ? *c + 32 : *c);
    }

    if (label[0] >= 'a' && label[0] <= 'z') {
        label[0] -= 32;
    }

    return 1;
}

void desktop_toggle_menu_ex(int injected)
{
    if (s_menu) {
        menu_close();
        return;
    }

    status_pop_close();

    i32 y = MENU_SEARCH_H + MENU_PAD;
    s_nitems = 0;
    s_menu_q[0] = 0;
    s_menu_qlen = 0;
    s_menu_nflt = 0;

    if (!menu_load_config(&y)) {
        menu_add("Terminal", "", "", ACT_TERMINAL, 0, C_GREEN, &y);
        for (u32 i = 0; i < g_boot.nfiles; i++) { /* every GUI program on the boot volume */
            if (s_nitems >= (int)ARRAY_LEN(s_item) - MENU_SYS_TAIL) {
                break;
            }

            const char *name = g_boot.files[i].name;
            char label[40];

            if (!menu_boot_app_label(name, label, sizeof label)) {
                continue;
            }

            menu_add(label, name, "", ACT_RUN, 0, app_accent(label), &y);
        }
    }

    menu_cfg_reload_async();

    if (!s_ai_off) {
        menu_add("Petra AI", CHAT_EXE, "", ACT_RUN, 0, C_MAUVE, &y);
    }

    /* Footer + diagnostic tail order keeps keyboard Up wrap: Shut down, Restart, About, Diag. */
    s_menu_foot_idx[0] = s_nitems;
    menu_add_ex("Settings", "C:\\PetraOS\\system\\settings.exe", "", ACT_RUN, 0, C_MAUVE, 1, &y);
    menu_add("System Diag", "", "", ACT_DIAG, 1, C_TEAL, &y);
    menu_add("About PetraOS", "", "", ACT_ABOUT, 0, C_YELLOW, &y);
    s_menu_foot_idx[1] = s_nitems;
    menu_add_ex("Restart", "", "", ACT_REBOOT, 0, C_PEACH, 1, &y);
    s_menu_foot_idx[2] = s_nitems;
    menu_add_ex("Shut down", "", "", ACT_SHUTDOWN, 0, C_RED, 1, &y);

    s_menu_sel = -1;
    s_menu_foot_hover = -1;
    s_menu_injected = (injected || dev_injected_within(2 * HZ)) ? 1 : 0;
    i32 content_h = y + MENU_PAD + MENU_FOOT_H;

    i32 max_h = g_scr_h - PANEL_H - 14;
    if (max_h < MENU_SEARCH_H + MENU_ITEM_H + 2 * MENU_PAD + MENU_FOOT_H) {
        max_h = MENU_SEARCH_H + MENU_ITEM_H + 2 * MENU_PAD + MENU_FOOT_H;
    }

    i32 mh = content_h;
    s_menu_scroll = 0;

    if (mh > max_h) {
        s_menu_max_scroll = content_h - max_h;
        mh = max_h;
    } else {
        s_menu_max_scroll = 0;
    }

    i32 my = g_scr_h - PANEL_H - mh - 8;
    if (my < 6) {
        my = 6;
    }

    s_menu = wm_create("", 8, my, MENU_W, mh, WF_POPUP | WF_TOPMOST | WF_NOLIST | WF_GLASS,
                       menu_event, NULL, NULL);
    if (!s_menu) {
        s_menu_injected = 0;
        return;
    }

    menu_draw();
    wm_show(s_menu, 1);
    wm_focus(s_menu);
    panel_changed();
}

void desktop_toggle_menu(void) { desktop_toggle_menu_ex(0); }

/* ---------------------------------------------------------------- panel */

static void panel_changed(void);

#define MAX_PIN_APPS 5
static Window *s_panel;
static int s_panel_dirty, s_panel_hover = -1, s_pin_hover = -1, s_status_hover, s_shot_hover,
                          s_rec_hover, s_dev_hover, s_cpu_hover, s_mem_hover, s_more_hover;
static Rect s_pin_rects[MAX_PIN_APPS];
static int s_pin_count;
static Rect s_status_rect, s_net_rect, s_vol_rect, s_clock_rect;
static Rect s_shot_rect, s_rec_rect, s_dev_rect, s_cpu_rect, s_mem_rect, s_more_rect;
static int s_rec_active;
static u32 s_rec_elapsed_sec;
static u32 s_rec_toggle_seq;

/* ------------------------------------------- Taskbar Agent Pills (tx) */
#define MAX_TX_PILLS 4
static TxDesktopItem s_tx_items[MAX_TX_PILLS];
static Rect s_tx_rects[MAX_TX_PILLS];
static int s_tx_count;
static int s_tx_hover = -1;
static Window *s_tx_pop;
static u32 s_tx_pop_id;
static int s_tx_pop_injected;
static Rect s_tx_btn_commit, s_tx_btn_discard;

void desktop_tx_changed(void)
{
    s_panel_dirty = 1;

    if (s_panel) {
        wm_request_frame();
    }
}

static void tx_pop_close(void)
{
    if (s_tx_pop) {
        wm_destroy(s_tx_pop);
    }
}

static void tx_pop_draw(void)
{
    if (!s_tx_pop) {
        return;
    }

    Surface s = wm_client(s_tx_pop);
    i32 W = s.w, H = s.h;
    gfx_fill(&s, NULL, rect(0, 0, W, H), C_MANTLE);
    gfx_frame(&s, NULL, rect(0, 0, W, H), C_SURFACE2);
    gfx_vgrad(&s, NULL, rect(1, 1, W - 1, 32), 0x24273D, C_MANTLE);
    gfx_fill(&s, NULL, rect(1, 32, W - 1, 33), C_SURFACE0);
    char hdr[64];
    ksnprintf(hdr, sizeof hdr, "Sandbox Transaction #%u", s_tx_pop_id);
    gfx_text(&s, NULL, 12, (32 - font_ui_bold.height) / 2, &font_ui_bold, hdr, -1, C_LAVENDER, -1);

    char diff[1536];
    diff[0] = 0;
    tx_format_diff_text(s_tx_pop_id, diff, sizeof diff);
    i32 y = 42;
    const char *p = diff;
    int hidden_lines = 0;
    while (*p) {
        const char *nl = p;
        while (*nl && *nl != '\n') {
            nl++;
        }

        if (y + font_mono.height >= H - 56) {
            hidden_lines++;
        } else {
            i32 ll = (i32)(nl - p);
            u32 col = C_SUBTEXT;

            if (ll >= 3 && p[2] == '+') {
                col = C_GREEN;
            } else if (ll >= 3 && p[2] == '~') {
                col = C_YELLOW;
            } else if (ll >= 3 && p[2] == '-') {
                col = C_RED;
            }

            i32 fit = gfx_text_fit(&font_mono, p, ll, W - 24);
            gfx_text(&s, NULL, 12, y, &font_mono, p, fit, col, -1);
            y += font_mono.height + 3;
        }

        p = *nl ? nl + 1 : nl;
    }

    if (hidden_lines > 0) {
        char more[64];
        ksnprintf(more, sizeof more, "... (+%d more line(s); run 'tx diff %u')", hidden_lines,
                  s_tx_pop_id);
        gfx_text(&s, NULL, 12, H - 54, &font_ui_sm, more, -1, C_PEACH, -1);
    }

    s_tx_btn_commit = rect(14, H - 38, W / 2 - 6, H - 10);
    s_tx_btn_discard = rect(W / 2 + 6, H - 38, W - 14, H - 10);
    gfx_round(&s, NULL, s_tx_btn_commit, 6, 0x22382B);
    gfx_round_frame(&s, NULL, s_tx_btn_commit, 6, C_GREEN);
    gfx_text(&s, NULL, s_tx_btn_commit.x0 + 28,
             (s_tx_btn_commit.y0 + s_tx_btn_commit.y1 - font_ui_bold.height) / 2, &font_ui_bold,
             "Commit to C:", -1, C_GREEN, -1);

    gfx_round(&s, NULL, s_tx_btn_discard, 6, 0x3A1E28);
    gfx_round_frame(&s, NULL, s_tx_btn_discard, 6, C_RED);
    gfx_text(&s, NULL, s_tx_btn_discard.x0 + 44,
             (s_tx_btn_discard.y0 + s_tx_btn_discard.y1 - font_ui_bold.height) / 2, &font_ui_bold,
             "Discard", -1, C_RED, -1);
    wm_damage_all(s_tx_pop);
}

/* M23: run tx_commit/tx_discard off the WM thread so disk I/O never stalls compositing. */
static void tx_pop_worker(void *arg)
{
    u64 packed = (u64)(usize)arg;
    u32 id = (u32)(packed & 0xFFFFFFFFull);

    int do_commit = (int)(packed >> 32);
    if (do_commit) {
        if (tx_commit(id)) {
            desktop_toast("Sandbox changes committed to C:", C_GREEN);
        } else {
            desktop_toast("Sandbox commit failed (see console)", C_RED);
        }
    } else {
        if (tx_discard(id)) {
            desktop_toast("Sandbox changes discarded", C_PEACH);
        }
    }

    thread_exit();
}

static void tx_pop_event(Window *w, const WmEvent *e)
{
    (void)w;

    if (e->injected) {
        s_tx_pop_injected = 1;
    }

    switch (e->type) {
    case WE_MOUSE_UP: {
        int was_inj = (e->injected || s_tx_pop_injected || dev_injected_within(2 * HZ)) ? 1 : 0;
        u32 id = s_tx_pop_id;

        if (rect_has(s_tx_btn_commit, e->x, e->y)) {
            tx_pop_close();

            if (was_inj && !dev_allow_hw()) {
                desktop_toast("TX commit blocked on remote input", C_RED);
                break;
            }

            thread_create("txcommit", tx_pop_worker, (void *)(usize)((1ull << 32) | id), NULL,
                          as_kernel(), 0);
        } else if (rect_has(s_tx_btn_discard, e->x, e->y)) {
            tx_pop_close();
            thread_create("txdiscard", tx_pop_worker, (void *)(usize)(u64)id, NULL, as_kernel(), 0);
        }

        break;
    }
    case WE_KEY:
        if (e->down && e->vk == 0x1B) {
            tx_pop_close();
        }

        break;
    case WE_FOCUS:
        if (!e->down) {
            tx_pop_close();
        }

        break;
    case WE_DESTROY:
        s_tx_pop = NULL;
        s_tx_pop_id = 0;
        s_tx_pop_injected = 0;
        break;
    }
}

static void tx_pop_open(u32 id, i32 anchor_x, int injected)
{
    if (s_tx_pop) {
        u32 prev = s_tx_pop_id;
        tx_pop_close();

        if (prev == id) {
            return;
        }
    }

    status_pop_close();

    i32 pw = 420, ph = 240;

    i32 px = anchor_x - pw / 2;
    if (px < 8) {
        px = 8;
    }

    if (px + pw > g_scr_w - 8) {
        px = g_scr_w - pw - 8;
    }

    i32 py = g_scr_h - PANEL_H - ph - 8;
    if (py < 8) {
        py = 8;
    }

    s_tx_pop_id = id;
    s_tx_pop_injected = (injected || dev_injected_within(2 * HZ)) ? 1 : 0;

    s_tx_pop = wm_create("", px, py, pw, ph,
                         WF_SYSTEM_PANEL | WF_POPUP | WF_TOPMOST | WF_NOLIST | WF_GLASS,
                         tx_pop_event, NULL, NULL);
    if (!s_tx_pop) {
        return;
    }

    tx_pop_draw();
    wm_show(s_tx_pop, 1);
    wm_focus(s_tx_pop);
}

/* ------------------------------------------- Unified Command Palette (Super+Space) */
#define PAL_W       600
#define PAL_BAR_H   58 /* search text */
#define PAL_ROW_H   44
#define PAL_SEC_H   28 /* title of a group of results */
#define PAL_FOOT_H  36
#define PAL_MAX_RES 32

enum { PAL_CALC = 1, PAL_WIN, PAL_APP, PAL_FILE, PAL_SHELL, PAL_AI };
enum PalFileKind {
    PAL_FK_OTHER = 0,
    PAL_FK_EXE = 1,
    PAL_FK_SCRIPT = 2,
    PAL_FK_IMAGE = 3,
    PAL_FK_VIDEO = 4,
    PAL_FK_TEXT = 5,
};
typedef struct PalRow {
    int kind;
    char title[64];
    char sub[128];
    char payload[VFS_PATH];
    char args[128];
    Window *win;
    u32 accent;
    i32 y;
    u8 sub_is_hint;
} PalRow;

static Window *s_pal;
static char s_pal_q[128];
static usize s_pal_qlen;
static PalRow s_pal_rows[PAL_MAX_RES];
static int s_pal_nrows;
static int s_pal_sel;
static int s_pal_injected;
static i32 s_pal_scroll, s_pal_content_h, s_pal_view_h;

static int pal_ci_has(const char *hay, const char *needle)
{
    if (!needle || !*needle) {
        return 1;
    }

    usize nl = kstrlen(needle);
    for (const char *p = hay; *p; p++) {
        if (kstrnicmp(p, needle, nl) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Pure 64-bit integer recursive-descent arithmetic evaluator (zero FPU in kernel). */
typedef struct CalcCtx {
    const char *p;
    int err;
    int has_op;
} CalcCtx;
static i64 calc_expr(CalcCtx *c);
static void calc_ws(CalcCtx *c)
{
    while (*c->p == ' ' || *c->p == '\t') {
        c->p++;
    }
}
static i64 calc_factor(CalcCtx *c)
{
    calc_ws(c);

    if (*c->p == '-') {
        c->p++;
        c->has_op = 1;
        return -calc_factor(c);
    }

    if (*c->p == '+') {
        c->p++;
        return calc_factor(c);
    }

    if (*c->p == '(') {
        c->p++;
        i64 v = calc_expr(c);
        calc_ws(c);

        if (*c->p != ')') {
            c->err = 1;
            return 0;
        }

        c->p++;
        return v;
    }

    if (*c->p < '0' || *c->p > '9') {
        c->err = 1;
        return 0;
    }

    i64 v = 0;
    while (*c->p >= '0' && *c->p <= '9') {
        i64 d = *c->p - '0';
        if (v > (9223372036854775807LL - d) / 10) {
            c->err = 1;
            return 0;
        }

        v = v * 10 + d;
        c->p++;
    }
    return v;
}
static i64 calc_term(CalcCtx *c)
{
    static const i64 k_i64_min = (-9223372036854775807LL - 1);
    i64 v = calc_factor(c);
    for (;;) {
        calc_ws(c);

        if (*c->p == '*') {
            c->p++;
            c->has_op = 1;
            v *= calc_factor(c);
        } else if (*c->p == '/') {
            c->p++;
            c->has_op = 1;

            i64 d = calc_factor(c);
            if (!d || (v == k_i64_min && d == -1)) {
                c->err = 1;
                return 0;
            }

            v /= d;
        } else if (*c->p == '%') {
            c->p++;
            c->has_op = 1;

            i64 d = calc_factor(c);
            if (!d || (v == k_i64_min && d == -1)) {
                c->err = 1;
                return 0;
            }

            v %= d;
        } else {
            break;
        }
    }
    return v;
}
static i64 calc_expr(CalcCtx *c)
{
    i64 v = calc_term(c);
    for (;;) {
        calc_ws(c);

        if (*c->p == '+') {
            c->p++;
            c->has_op = 1;
            v += calc_term(c);
        } else if (*c->p == '-') {
            c->p++;
            c->has_op = 1;
            v -= calc_term(c);
        } else {
            break;
        }
    }
    return v;
}
static int pal_try_calc(const char *q, i64 *out)
{
    while (*q == ' ' || *q == '\t') {
        q++;
    }

    int forced = (*q == '=');
    if (forced) {
        q++;
    }

    CalcCtx c = {q, 0, 0};
    i64 v = calc_expr(&c);
    calc_ws(&c);

    if (c.err || *c.p != 0 || (!forced && !c.has_op)) {
        return 0;
    }

    *out = v;
    return 1;
}

static const char *pal_file_ext(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '\\' || *p == '/') {
            base = p + 1;
        }
    }
    const char *dot = NULL;
    for (const char *p = base; *p; p++) {
        if (*p == '.') {
            dot = p;
        }
    }
    return (dot && dot[1]) ? dot + 1 : "";
}

static int pal_ext_in(const char *ext, const char *const *list, usize n)
{
    if (!ext || !*ext) {
        return 0;
    }

    for (usize i = 0; i < n; i++) {
        if (kstricmp(ext, list[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static int pal_file_kind(const char *path)
{
    static const char *const k_script[] = {"cmd", "bat", "sh"};
    static const char *const k_img[] = {"png", "jpg", "jpeg", "jpe", "jfif",
                                        "bmp", "dib", "gif",  "ppm", "pgm"};
    static const char *const k_vid[] = {"webm", "mkv"};
    static const char *const k_txt[] = {
        "txt", "md",  "log",  "cfg", "ini", "conf", "json",  "xml", "yaml", "yml", "toml", "csv",
        "tsv", "c",   "h",    "cpp", "hpp", "cc",   "cxx",   "inl", "asm",  "s",   "py",   "js",
        "ts",  "css", "html", "htm", "sql", "mk",   "cmake", "rc",  "def",  "env", "ps1"};

    const char *ext = pal_file_ext(path);
    if (kstricmp(ext, "exe") == 0) {
        return PAL_FK_EXE;
    }

    if (pal_ext_in(ext, k_script, ARRAY_LEN(k_script))) {
        return PAL_FK_SCRIPT;
    }

    if (pal_ext_in(ext, k_img, ARRAY_LEN(k_img))) {
        return PAL_FK_IMAGE;
    }

    if (pal_ext_in(ext, k_vid, ARRAY_LEN(k_vid))) {
        return PAL_FK_VIDEO;
    }

    if (pal_ext_in(ext, k_txt, ARRAY_LEN(k_txt))) {
        return PAL_FK_TEXT;
    }

    return PAL_FK_OTHER;
}

static const char *pal_file_icon(const char *path)
{
    switch (pal_file_kind(path)) {
    case PAL_FK_SCRIPT: return "Terminal";
    case PAL_FK_IMAGE: return "Images";
    case PAL_FK_VIDEO: return "Player";
    case PAL_FK_TEXT: return "Edit";
    default: return "Files";
    }
}

static PalRow *pal_add(int kind, const char *title, const char *sub, const char *payload,
                       Window *win, u32 accent)
{
    if (s_pal_nrows >= PAL_MAX_RES || (s_ai_off && kind == PAL_AI)) {
        return NULL;
    }

    PalRow *r = &s_pal_rows[s_pal_nrows++];
    memset(r, 0, sizeof *r);
    r->kind = kind;
    kstrlcpy(r->title, title, sizeof r->title);
    kstrlcpy(r->sub, sub, sizeof r->sub);

    if (payload) {
        kstrlcpy(r->payload, payload, sizeof r->payload);
    }

    r->win = win;
    r->accent = accent;
    return r;
}

static void pal_add_ai_disabled(void)
{
    PalRow *r = pal_add(PAL_APP, "Petra AI is disabled", "Click to open Settings -> Petra AI",
                        "C:\\PetraOS\\system\\settings.exe", NULL, C_MAUVE);
    if (r) {
        kstrlcpy(r->args, "--ai", sizeof r->args);
        r->sub_is_hint = 1;
    }
}

static void pal_rebuild(void)
{
    static const struct {
        const char *label;
        const char *flag;
    } k_settings_pages[] = {
        {"Settings: Display", "--display"},
        {"Settings: Sound", "--sound"},
        {"Settings: Network", "--network"},
        {"Settings: Devices", "--devices"},
        {"Settings: Petra AI", "--ai"},
        {"Settings: Prompts", "--prompts"},
        {"Settings: Security", "--security"},
        {"Settings: Compatibility", "--compatibility"},
        {"Settings: Environment", "--environment"},
        {"Settings: Taskbar", "--taskbar"},
        {"Settings: Apps", "--apps"},
        {"Settings: System", "--system"},
    };
    s_pal_nrows = 0;
    const char *q = s_pal_q;
    while (*q == ' ' || *q == '\t') {
        q++;
    }

    if (q[0] == '>') {
        const char *cmd = q + 1;
        while (*cmd == ' ') {
            cmd++;
        }
        pal_add(PAL_SHELL, cmd[0] ? cmd : "Run shell command...", "Terminal shell", cmd, NULL,
                C_GREEN);
        s_pal_sel = 0;
        return;
    }

    if (q[0] == '?') {
        if (s_ai_off) {
            pal_add_ai_disabled();
            s_pal_sel = 0;
            return;
        }

        const char *ask = q + 1;
        while (*ask == ' ') {
            ask++;
        }
        pal_add(PAL_AI, ask[0] ? ask : "Ask Petra AI...", "System AI Bus (\\\\.\\pipe\\ai)", ask,
                NULL, C_MAUVE);
        s_pal_sel = 0;
        return;
    }

    i64 calc_v = 0;
    if (q[0] && pal_try_calc(q, &calc_v)) {
        char res[64];
        ksnprintf(res, sizeof res, "= %lld", calc_v);
        pal_add(PAL_CALC, res, "Calculator (Enter copies to clipboard)", res + 2, NULL, C_YELLOW);
    }

    /* The last row is kept for the question to Petra AI when something was typed and AI is enabled.
     */
    int max = (q[0] && !s_ai_off) ? PAL_MAX_RES - 1 : PAL_MAX_RES;

    for (Window *w = wm_next(NULL); w && s_pal_nrows < max; w = wm_next(w)) {
        if (!w->visible || (w->flags & (WF_NOLIST | WF_NOFOCUS | WF_POPUP))) {
            continue;
        }

        if (pal_ci_has(w->title, q)) {
            pal_add(PAL_WIN, w->title, "Open window", NULL, w, app_accent(w->title));
        }
    }

    /* When empty, show all open windows plus up to 5 quick apps; when filtering, fill up to max. */
    int app_lim = q[0] ? max : (s_pal_nrows + 5 < max ? s_pal_nrows + 5 : max);

    /* The same applications as the menu: apps.cfg, or the GUI programs of the boot volume. */
    if (s_menu_cfg_loaded) {
        for (int i = 0; i < s_menu_cfg_count && s_pal_nrows < app_lim; i++) {
            const MenuCfgEntry *e = &s_menu_cfg_cache[i];
            if (!pal_ci_has(e->label, q)) {
                continue;
            }

            PalRow *r = pal_add(PAL_APP, e->label, "", e->path, NULL, app_accent(e->label));
            if (r) {
                kstrlcpy(r->args, e->args, sizeof r->args);
            }
        }
    } else {
        if (pal_ci_has("Terminal", q) && s_pal_nrows < app_lim) {
            pal_add(PAL_APP, "Terminal", "", "", NULL, C_GREEN);
        }

        for (u32 i = 0; i < g_boot.nfiles && s_pal_nrows < app_lim; i++) {
            char label[40];

            if (!menu_boot_app_label(g_boot.files[i].name, label, sizeof label) ||
                !pal_ci_has(label, q)) {
                continue;
            }

            pal_add(PAL_APP, label, "", g_boot.files[i].name, NULL, app_accent(label));
        }
    }

    if (q[0] && !s_ai_off && s_pal_nrows < max && pal_ci_has("Petra AI", q)) {
        pal_add(PAL_APP, "Petra AI", "", CHAT_EXE, NULL, C_MAUVE);
    }

    if (q[0] && s_pal_nrows < max && pal_ci_has("Settings", q)) {
        pal_add(PAL_APP, "Settings", "", "C:\\PetraOS\\system\\settings.exe", NULL, C_MAUVE);
    }

    if (q[0]) {
        for (usize i = 0; i < ARRAY_LEN(k_settings_pages) && s_pal_nrows < max; i++) {
            if (!pal_ci_has(k_settings_pages[i].label, q)) {
                continue;
            }

            PalRow *r = pal_add(PAL_APP, k_settings_pages[i].label, "Settings",
                                "C:\\PetraOS\\system\\settings.exe", NULL, C_MAUVE);
            if (r) {
                kstrlcpy(r->args, k_settings_pages[i].flag, sizeof r->args);
            }
        }
    }

    /* Files, from 2 letters on */
    if (kstrlen(q) >= 2 && fs_mounted()) {
        static const char *const k_dirs[] = {"C:\\", "C:\\Home\\Desktop\\", "C:\\Home\\Documents\\",
                                             "C:\\Home\\Downloads\\"};
        for (usize d = 0; d < ARRAY_LEN(k_dirs); d++) {
            u64 cookie = 0;
            FsStat st;
            int checked = 0;
            while (checked++ < 64 && s_pal_nrows < max &&
                   vfs_readdir(k_dirs[d], &cookie, &st) > 0) {
                if ((st.attr & FS_ATTR_DIR) || !pal_ci_has(st.name, q)) {
                    continue;
                }

                char fpath[VFS_PATH];
                ksnprintf(fpath, sizeof fpath, "%s%s", k_dirs[d], st.name);
                pal_add(PAL_FILE, st.name, k_dirs[d], fpath, NULL, C_SUBTEXT);
            }
        }
    }

    if (q[0]) {
        pal_add(PAL_AI, q, "Ask Petra AI", q, NULL, C_MAUVE);
    }

    if (s_pal_sel >= s_pal_nrows) {
        s_pal_sel = s_pal_nrows > 0 ? s_pal_nrows - 1 : 0;
    }

    s_pal_scroll = 0;
}

static void pal_close(void)
{
    if (s_pal) {
        wm_destroy(s_pal);
    }
}

static const char *pal_section(int kind)
{
    switch (kind) {
    case PAL_CALC: return "Calculator";
    case PAL_WIN: return "Open windows";
    case PAL_APP: return "Apps";
    case PAL_FILE: return "Files";
    case PAL_SHELL: return "Run in the terminal";
    default: return "Petra AI";
    }
}

static const char *pal_verb(int kind)
{
    switch (kind) {
    case PAL_CALC: return "Copy";
    case PAL_WIN: return "Switch to";
    case PAL_SHELL: return "Run";
    case PAL_AI: return "Ask";
    default: return "Open";
    }
}

/* Places the rows below the titles of their groups; returns the clamped height of the window. */
static i32 pal_layout(void)
{
    i32 y = PAL_BAR_H + 1;
    for (int i = 0; i < s_pal_nrows; i++) {
        if (!i || s_pal_rows[i].kind != s_pal_rows[i - 1].kind) {
            y += PAL_SEC_H;
        }

        s_pal_rows[i].y = y;
        y += PAL_ROW_H;
    }
    s_pal_content_h = (y - (PAL_BAR_H + 1)) + 8;
    i32 want = y + 8 + PAL_FOOT_H;

    i32 py = (g_scr_h - PANEL_H) / 6;
    if (py < 8) {
        py = 8;
    }

    i32 max_h = g_scr_h - py - PANEL_H - 16;
    if (max_h < PAL_BAR_H + PAL_FOOT_H + PAL_ROW_H + PAL_SEC_H) {
        max_h = PAL_BAR_H + PAL_FOOT_H + PAL_ROW_H + PAL_SEC_H;
    }

    if (want > max_h) {
        want = max_h;
    }

    s_pal_view_h = want - (PAL_BAR_H + 1) - PAL_FOOT_H;

    i32 max_scroll = s_pal_content_h > s_pal_view_h ? s_pal_content_h - s_pal_view_h : 0;
    if (s_pal_scroll > max_scroll) {
        s_pal_scroll = max_scroll;
    }

    if (s_pal_scroll < 0) {
        s_pal_scroll = 0;
    }

    return want;
}

static void pal_ensure_vis(void)
{
    if (s_pal_sel < 0 || s_pal_sel >= s_pal_nrows) {
        return;
    }

    pal_layout();
    i32 top = s_pal_rows[s_pal_sel].y - (PAL_BAR_H + 1);

    if (!s_pal_sel || s_pal_rows[s_pal_sel].kind != s_pal_rows[s_pal_sel - 1].kind) {
        top -= PAL_SEC_H;
    }

    i32 bot = (s_pal_rows[s_pal_sel].y - (PAL_BAR_H + 1)) + PAL_ROW_H + 4;

    if (top < s_pal_scroll) {
        s_pal_scroll = top;
    } else if (bot > s_pal_scroll + s_pal_view_h) {
        s_pal_scroll = bot - s_pal_view_h;
    }

    i32 max_scroll = s_pal_content_h > s_pal_view_h ? s_pal_content_h - s_pal_view_h : 0;
    if (s_pal_scroll > max_scroll) {
        s_pal_scroll = max_scroll;
    }

    if (s_pal_scroll < 0) {
        s_pal_scroll = 0;
    }
}

static int pal_hit(i32 x, i32 y)
{
    i32 list_top = PAL_BAR_H + 1;

    i32 list_bot = list_top + s_pal_view_h;
    if (y < list_top || y >= list_bot) {
        return -1;
    }

    for (int i = 0; i < s_pal_nrows; i++) {
        i32 ry = s_pal_rows[i].y - s_pal_scroll;
        if (rect_has(rect_wh(10, ry, PAL_W - 20, PAL_ROW_H), x, y)) {
            return i;
        }
    }
    return -1;
}

/* A key cap with its right edge at rx; returns its left edge. */
static i32 pal_key(Surface *s, const Rect *clip, i32 rx, i32 cy, const char *text)
{
    i32 w = gfx_text_w(&font_ui_sm, text, -1) + 12;
    Rect r = rect(rx - w, cy - 10, rx, cy + 10);
    gfx_round(s, clip, r, 5, C_SURFACE0);
    gfx_round_frame(s, clip, r, 5, C_SURFACE1);
    gfx_text(s, clip, r.x0 + 6, cy - font_ui_sm.height / 2, &font_ui_sm, text, -1, C_SUBTEXT, -1);
    return rx - w;
}

/* Text that ends in "..." when it is wider than w. */
static void pal_text(Surface *s, const Rect *clip, i32 x, i32 y, i32 w, const Font *f,
                     const char *text, u32 col)
{
    if (gfx_text_w(f, text, -1) <= w) {
        gfx_text(s, clip, x, y, f, text, -1, col, -1);
        return;
    }

    i32 n = gfx_text_fit(f, text, -1, w - gfx_text_w(f, "...", 3));
    gfx_text(s, clip, x, y, f, text, n, col, -1);
    gfx_text(s, clip, x + gfx_text_w(f, text, n), y, f, "...", 3, col, -1);
}

static const char *pal_row_icon(const PalRow *r)
{
    switch (r->kind) {
    case PAL_CALC: return "Calc";
    case PAL_FILE: return pal_file_icon(r->payload);
    case PAL_SHELL: return "Terminal";
    case PAL_AI: return "Petra AI";
    default: return r->title;
    }
}

static const char *pal_row_right_label(const PalRow *r, int sel)
{
    if (r->sub_is_hint) {
        return r->sub;
    }

    if (sel) {
        return pal_verb(r->kind);
    }

    if (r->kind == PAL_WIN) {
        return "";
    }

    return r->sub;
}

static void pal_draw(void)
{
    if (!s_pal) {
        return;
    }

    i32 want = pal_layout();
    if (wm_client(s_pal).h != want) {
        wm_resize(s_pal, PAL_W, want);
    }

    Surface s = wm_client(s_pal);
    i32 W = s.w, H = s.h;
    gfx_fill(&s, NULL, rect(0, 0, W, H), C_MANTLE);
    gfx_frame(&s, NULL, rect(0, 0, W, H), 0x4A4E6A);

    /* Search text */
    gfx_ellipse(&s, NULL, rect_wh(22, 20, 14, 14), 0, 0, C_OVERLAY1, 2);
    gfx_line(&s, NULL, 34, 32, 39, 37, 2, C_OVERLAY1);
    i32 ty = (PAL_BAR_H - font_ui_lg.height) / 2, tx = 54;

    if (s_pal_qlen > 0) {
        const char *q = s_pal_q; /* the end stays visible */
        while (*q && gfx_text_w(&font_ui_lg, q, -1) > W - tx - 24) {
            q++;
        }
        gfx_text(&s, NULL, tx, ty, &font_ui_lg, q, -1, C_TEXT, -1);
        tx += gfx_text_w(&font_ui_lg, q, -1) + 2;
    } else {
        gfx_text(&s, NULL, tx + 6, ty, &font_ui_lg, s_ai_off ? "Search" : "Search or ask Petra", -1,
                 C_OVERLAY0, -1);
    }

    gfx_fill(&s, NULL, rect(tx, ty + 3, tx + 2, ty + font_ui_lg.height - 3), C_BLUE);
    gfx_fill(&s, NULL, rect(1, PAL_BAR_H, W - 1, PAL_BAR_H + 1), C_SURFACE0);

    Rect clip = rect(1, PAL_BAR_H + 1, W - 1, H - PAL_FOOT_H);
    int has_sb = (s_pal_content_h > s_pal_view_h && s_pal_view_h > 0);
    i32 row_r = has_sb ? W - 16 : W - 10;
    for (int i = 0; i < s_pal_nrows; i++) {
        const PalRow *r = &s_pal_rows[i];
        int sel = (i == s_pal_sel);
        i32 ry = r->y - s_pal_scroll;
        i32 cy = ry + PAL_ROW_H / 2;

        if (ry + PAL_ROW_H < clip.y0 || ry - PAL_SEC_H > clip.y1) {
            continue;
        }

        if (!i || r->kind != s_pal_rows[i - 1].kind) {
            gfx_text(&s, &clip, 22, ry - PAL_SEC_H + 9, &font_ui_sm, pal_section(r->kind), -1,
                     C_OVERLAY1, -1);
        }

        if (sel) {
            gfx_round(&s, &clip, rect(10, ry + 1, row_r, ry + PAL_ROW_H - 1), 8, C_SURFACE0);
        }

        gfx_round(&s, &clip, rect_wh(20, cy - 15, 30, 30), 8,
                  gfx_mix(r->accent, sel ? C_SURFACE0 : C_MANTLE, 40));
        const char *icon = pal_row_icon(r);

        if (cy - 6 >= clip.y0 && cy + 6 <= clip.y1) {
            draw_app_icon(&s, 29, cy - 6, icon, r->accent);
        }

        i32 rx = has_sb ? W - 26 : W - 22;
        const char *right = pal_row_right_label(r, sel);

        if (sel) {
            rx = pal_key(&s, &clip, rx, cy, "Enter") - 8;
        }

        rx -= gfx_text_w(&font_ui_sm, right, -1);
        gfx_text(&s, &clip, rx, cy - font_ui_sm.height / 2, &font_ui_sm, right, -1,
                 sel ? C_SUBTEXT : C_OVERLAY0, -1);
        const Font *f = sel ? &font_ui_bold : &font_ui;
        pal_text(&s, &clip, 62, cy - f->height / 2, rx - 62 - 14, f, r->title,
                 sel ? C_TEXT : 0xBAC2DE);
    }

    if (has_sb) {
        i32 track = s_pal_view_h - 8;

        i32 thumb_h = track * s_pal_view_h / s_pal_content_h;
        if (thumb_h < 24) {
            thumb_h = 24;
        }

        i32 max_s = s_pal_content_h - s_pal_view_h;
        i32 ty_sb = (PAL_BAR_H + 5) + (max_s > 0 ? (track - thumb_h) * s_pal_scroll / max_s : 0);
        gfx_round(&s, NULL, rect(W - 8, ty_sb, W - 4, ty_sb + thumb_h), 2, C_SURFACE2);
    }

    /* What else can be typed, and the keys */
    i32 fy = H - PAL_FOOT_H, cy = fy + PAL_FOOT_H / 2, y = cy - font_ui_sm.height / 2, x = W - 22;
    gfx_fill(&s, NULL, rect(1, fy, W - 1, H - 1), C_MANTLE);
    gfx_fill(&s, NULL, rect(1, fy, W - 1, fy + 1), C_SURFACE0);
    gfx_text(&s, NULL, 22, y, &font_ui_sm,
             s_ai_off ? "> run    = calculate" : "? ask    > run    = calculate", -1, C_OVERLAY1,
             -1);
    x -= gfx_text_w(&font_ui_sm, "Close", -1);
    gfx_text(&s, NULL, x, y, &font_ui_sm, "Close", -1, C_OVERLAY1, -1);
    pal_key(&s, NULL, x - 6, cy, "Esc");
    wm_damage_all(s_pal);
}

static void pal_push_term_cmd(const char *cmd, int injected)
{
    Term *t = s_terms[s_term_last].w ? &s_terms[s_term_last] : &s_terms[0];
    if (!input_in_readline(term_id(t))) {
        /* Target terminal is busy running a foreground process; pick an idle open
           terminal or open a fresh one so injected commands run immediately. */
        Term *idle = NULL;
        for (int i = 0; i < MAX_CONSOLES; i++) {
            if (s_terms[i].w && input_in_readline(i)) {
                idle = &s_terms[i];
                break;
            }
        }

        if (idle) {
            t = idle;
        } else {
            int prev_last = s_term_last;
            Window *prev_w = t->w;
            desktop_open_terminal_ex(1);

            if (s_terms[s_term_last].w &&
                (s_term_last != prev_last || s_terms[s_term_last].w != prev_w)) {
                t = &s_terms[s_term_last];
            } else if (!input_in_readline(term_id(t))) {
                return;
            }
        }
    }

    term_show(t);
    int id = term_id(t);

    if (injected) {
        dev_note_inject();
    }

    /* Clear any half-typed readline line so the injected command never concatenates onto it. */
    input_push(id, (char)KEY_SEL_ALL);
    input_push(id, '\b');
    for (const char *p = cmd; *p; p++) {
        input_push(id, *p);
    }
    input_push(id, '\n');
}

static void desktop_open_file(const char *path, const char *dir_hint, const char *title,
                              int injected)
{
    char qarg[VFS_PATH + 4];

    int fk = pal_file_kind(path);
    if (fk == PAL_FK_EXE) {
        menu_launch_app(path, "", title, injected);
    } else if (fk == PAL_FK_SCRIPT) {
        ksnprintf(qarg, sizeof qarg, "\"%s\"", path);
        pal_push_term_cmd(qarg, injected);
    } else if (fk == PAL_FK_IMAGE) {
        ksnprintf(qarg, sizeof qarg, "\"%s\"", path);
        menu_launch_app("C:\\PetraOS\\system\\images.exe", qarg, title, injected);
    } else if (fk == PAL_FK_VIDEO) {
        ksnprintf(qarg, sizeof qarg, "\"%s\"", path);
        menu_launch_app("C:\\PetraOS\\system\\player.exe", qarg, title, injected);
    } else if (fk == PAL_FK_TEXT) {
        ksnprintf(qarg, sizeof qarg, "\"%s\"", path);
        menu_launch_app("C:\\PetraOS\\system\\edit.exe", qarg, title, injected);
    } else {
        char dir[VFS_PATH];
        FsStat st;

        if (vfs_stat(path, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
            kstrlcpy(dir, path, sizeof dir);
        } else {
            const char *sep = NULL;
            for (const char *p = path; *p; p++) {
                if (*p == '\\' || *p == '/') {
                    sep = p;
                }
            }

            if (sep) {
                usize dl = (usize)(sep - path);
                if (dl == 2 && path[1] == ':') {
                    dl = 3;
                }

                if (dl >= sizeof dir) {
                    dl = sizeof dir - 1;
                }

                memcpy(dir, path, dl);
                dir[dl] = 0;
            } else {
                kstrlcpy(dir, (dir_hint && dir_hint[0]) ? dir_hint : "C:\\", sizeof dir);
            }
        }

        ksnprintf(qarg, sizeof qarg, "\"%s\"", dir);
        menu_launch_app("C:\\PetraOS\\system\\files.exe", qarg, "Files", injected);
    }
}

static void pal_activate(int idx, int injected)
{
    if (idx < 0 || idx >= s_pal_nrows) {
        pal_close();
        return;
    }

    PalRow r = s_pal_rows[idx];
    int was_inj = (injected || s_pal_injected || dev_injected_within(2 * HZ)) ? 1 : 0;
    pal_close();
    switch (r.kind) {
    case PAL_CALC:
        clip_set_text(r.payload, (u32)kstrlen(r.payload));
        desktop_toast(r.title, C_YELLOW);
        break;
    case PAL_WIN:
        if (r.win && r.win->used) {
            if (r.win->minimized) {
                wm_show(r.win, 1);
            }

            wm_focus(r.win);
        }

        break;
    case PAL_APP:
        if (!r.payload[0]) {
            desktop_open_terminal();
        } else {
            menu_launch_app(r.payload, r.args, r.title, was_inj);
        }

        break;
    case PAL_FILE: desktop_open_file(r.payload, r.sub, r.title, was_inj); break;
    case PAL_SHELL:
        if (r.payload[0]) {
            pal_push_term_cmd(r.payload, was_inj);
        }

        break;
    case PAL_AI: { /* the answer opens in a small window in place of the palette */
        char args[200];
        usize o = 0;
        for (const char *p = "--quick \""; *p; p++) {
            args[o++] = *p;
        }
        for (const char *p = r.payload; *p && o + 2 < sizeof args; p++) {
            args[o++] = (*p == '"') ? '\'' : *p;
        }

        if (args[o - 1] == '\\') {
            args[o - 1] = '/'; /* it would escape the closing quote */
        }

        args[o++] = '"';
        args[o] = 0;
        menu_launch_app(CHAT_EXE, r.payload[0] ? args : "", "Petra AI", was_inj);
        break;
    }
    }
}

static void pal_event(Window *w, const WmEvent *e)
{
    (void)w;

    if (e->injected) {
        s_pal_injected = 1;
    }

    switch (e->type) {
    case WE_KEY:
        if (!e->down) {
            break;
        }

        if (e->vk == VK_ESCAPE) {
            pal_close();
            break;
        }

        if (e->vk == VK_RETURN) {
            pal_activate(s_pal_sel, e->injected);
            break;
        }

        if (e->vk == VK_UP && s_pal_nrows > 0) {
            s_pal_sel = (s_pal_sel + s_pal_nrows - 1) % s_pal_nrows;
            pal_ensure_vis();
            pal_draw();
            break;
        }

        if (e->vk == VK_DOWN && s_pal_nrows > 0) {
            s_pal_sel = (s_pal_sel + 1) % s_pal_nrows;
            pal_ensure_vis();
            pal_draw();
            break;
        }

        if (!(e->mods & MOD_ALT) && (e->mods & MOD_CTRL) && e->vk == 'V') {
            char pbuf[sizeof s_pal_q];
            u32 pn = clip_get_text(pbuf, (u32)sizeof pbuf);
            while (pn > 0 && (pbuf[pn - 1] == '\r' || pbuf[pn - 1] == '\n')) {
                pn--;
            }
            int added = 0;
            for (u32 i = 0; i < pn && s_pal_qlen + 1 < sizeof s_pal_q; i++) {
                char ch = pbuf[i];
                if (ch == '\r') {
                    continue;
                }

                if (ch == '\n' || ch == '\t') {
                    ch = ' ';
                }

                if (ch >= 0x20 && ch < 0x7F) {
                    s_pal_q[s_pal_qlen++] = ch;
                    added = 1;
                }
            }

            if (added) {
                s_pal_q[s_pal_qlen] = 0;
                pal_rebuild();
                pal_draw();
            }

            break;
        }

        if (e->vk == VK_BACK) {
            if (s_pal_qlen > 0) {
                if (e->mods & MOD_CTRL) {
                    while (s_pal_qlen > 0 && s_pal_q[s_pal_qlen - 1] == ' ') {
                        s_pal_qlen--;
                    }
                    while (s_pal_qlen > 0 && s_pal_q[s_pal_qlen - 1] != ' ') {
                        s_pal_qlen--;
                    }
                    s_pal_q[s_pal_qlen] = 0;
                } else {
                    s_pal_q[--s_pal_qlen] = 0;
                }

                pal_rebuild();
                pal_draw();
            }

            break;
        }

        enum {
            ASCII_PRINTABLE_FIRST = 0x20,
            ASCII_PRINTABLE_END = 0x7F,
        };

        if (!(e->mods & (MOD_CTRL | MOD_ALT)) && e->ch >= ASCII_PRINTABLE_FIRST &&
            e->ch < ASCII_PRINTABLE_END && s_pal_qlen + 1 < sizeof s_pal_q) {
            s_pal_q[s_pal_qlen++] = (char)e->ch;
            s_pal_q[s_pal_qlen] = 0;
            pal_rebuild();
            pal_draw();
        }

        break;
    case WE_MOUSE_WHEEL:
        if (s_pal_content_h > s_pal_view_h) {
            i32 max_s = s_pal_content_h - s_pal_view_h;
            s_pal_scroll -= e->button * PAL_ROW_H;

            if (s_pal_scroll < 0) {
                s_pal_scroll = 0;
            }

            if (s_pal_scroll > max_s) {
                s_pal_scroll = max_s;
            }

            pal_draw();
        }

        break;
    case WE_MOUSE_MOVE: {
        int hit = pal_hit(e->x, e->y);
        if (hit >= 0 && hit != s_pal_sel) {
            s_pal_sel = hit;
            pal_draw();
        }

        break;
    }
    case WE_MOUSE_UP: {
        int hit = pal_hit(e->x, e->y);
        if (hit >= 0 && hit < s_pal_nrows) {
            pal_activate(hit, e->injected);
        }

        break;
    }
    case WE_FOCUS:
        if (!e->down) {
            pal_close();
        }

        break;
    case WE_DESTROY:
        s_pal = NULL;
        s_pal_injected = 0;
        break;
    }
}

void desktop_toggle_palette(void)
{
    if (s_pal) {
        pal_close();
        return;
    }

    if (s_menu) {
        menu_close();
    }

    if (s_tx_pop) {
        tx_pop_close();
    }

    status_pop_close();

    s_pal_q[0] = 0;
    s_pal_qlen = 0;
    s_pal_sel = 0;
    s_pal_injected = dev_injected_within(2 * HZ) ? 1 : 0;
    pal_rebuild();
    i32 px = (g_scr_w - PAL_W) / 2;
    i32 ph = pal_layout();
    i32 py = (g_scr_h - PANEL_H) / 6; /* the top stays where it is when the height changes */

    if (px < 8) {
        px = 8;
    }

    if (py < 8) {
        py = 8;
    }

    s_pal = wm_create("", px, py, PAL_W, ph, WF_SYSTEM_PANEL | WF_POPUP | WF_TOPMOST | WF_NOLIST,
                      pal_event, NULL, NULL);
    if (!s_pal) {
        return;
    }

    pal_draw();
    wm_show(s_pal, 1);
    wm_focus(s_pal);
}

u32 desktop_get_rec_toggle_seq(void) { return s_rec_toggle_seq; }

int desktop_is_rec_pid(u32 pid) { return (pid != 0u && pid == s_rec_pid) ? 1 : 0; }

int desktop_consume_rec_autostart(u32 pid)
{
    if (pid != 0u && s_rec_autostart_pid == pid) {
        u64 age = time_us() - s_rec_autostart_us;
        s_rec_autostart_pid = 0;
        s_rec_autostart_us = 0;

        if (age <= 10000000ull) {
            return 1;
        }
    }

    return 0;
}

/* Driven exclusively by the kernel capture subsystem (win32_capture.c). */
u32 desktop_set_rec_owner(int active, u32 elapsed_sec)
{
    int a = active ? 1 : 0;
    s_rec_stop_requested = 0;

    if (s_rec_active != a || (a && s_rec_elapsed_sec != elapsed_sec)) {
        s_rec_active = a;
        s_rec_elapsed_sec = a ? elapsed_sec : 0u;
        panel_changed();
    }

    return s_rec_toggle_seq;
}

/* Updates elapsed_sec only while kernel capture is active (never hides or fakes REC). */
u32 desktop_set_rec_state(int active, u32 elapsed_sec)
{
    (void)active;

    if (s_rec_active && s_rec_elapsed_sec != elapsed_sec) {
        s_rec_elapsed_sec = elapsed_sec;
        panel_changed();
    }

    return s_rec_toggle_seq;
}

static void rec_launch_thread(void *arg)
{
    int autostart = (arg != NULL) ? 1 : 0;
    const char *full = "C:\\PetraOS\\system\\recorder.exe";
    FsStat st;

    if (vfs_stat(full, &st) != FS_OK || (st.attr & FS_ATTR_DIR)) {
        s_rec_launching = 0;
        desktop_toast("Not found: recorder.exe", C_RED);
        thread_exit();
    }

    char cmdline[VFS_PATH + 32];

    if (autostart) {
        ksnprintf(cmdline, sizeof cmdline, "\"%s\" --autostart", full);
    } else {
        ksnprintf(cmdline, sizeof cmdline, "\"%s\"", full);
    }

    ProcSpawnOpts opts;
    memset(&opts, 0, sizeof opts);

    struct Process *p = proc_spawn_ex(full, cmdline, &opts);
    if (p) {
        s_rec_pid = p->pid;

        if (autostart) {
            s_rec_autostart_pid = p->pid;
            s_rec_autostart_us = time_us();
        }

        proc_detach(p);
    } else {
        desktop_toast("Failed to launch Screen Recorder", C_RED);
    }

    s_rec_launching = 0;
    thread_exit();
}

void desktop_toggle_record(int autostart)
{
    /* RECK-3/RECK-9: if capture is active, bump toggle seq for clean recorder stop
       and notify kernel capture (2nd click forces immediate cutoff). */
    if (s_rec_active) {
        int immediate = s_rec_stop_requested ? 1 : 0;
        s_rec_stop_requested = 1;
        s_rec_toggle_seq++;
        win32_capture_request_stop(immediate);
        return;
    }

    /* Verify tracked kernel-launched recorder PID is still alive. */
    if (s_rec_pid) {
        int alive = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            if (g_procs[i] && g_procs[i]->pid == s_rec_pid && g_procs[i]->state != P_EXITED) {
                alive = 1;
                break;
            }
        }

        if (!alive) {
            s_rec_pid = 0;
        }
    }

    /* RECK-9: match ONLY the kernel-launched recorder PID or trusted ramdisk recorder.exe,
       never an untrusted window merely titled "Screen Recorder". */
    for (Window *w = wm_next(NULL); w; w = wm_next(w)) {
        if (!w->owner || !w->visible || (w->flags & WF_NOLIST)) {
            continue;
        }

        int is_real_rec = (s_rec_pid && w->owner->pid == s_rec_pid) ||
                          proc_has_trust_cap(w->owner, TRUST_CAP_RECORDER);
        if (is_real_rec) {
            if (autostart) {
                s_rec_pid = w->owner->pid;
                s_rec_autostart_pid = w->owner->pid;
                s_rec_autostart_us = time_us();
                s_rec_toggle_seq++;
            } else {
                wm_focus(w);
            }

            return;
        }
    }

    if (s_rec_pid || s_rec_launching) {
        if (autostart) {
            if (s_rec_pid) {
                s_rec_autostart_pid = s_rec_pid;
                s_rec_autostart_us = time_us();
            }

            s_rec_toggle_seq++;
        }

        return;
    }

    s_rec_launching = 1;

    if (!thread_create("reclaunch", rec_launch_thread, (void *)(usize)(autostart ? 1 : 0), NULL,
                       as_kernel(), 0)) {
        s_rec_launching = 0;
        desktop_toast("Failed to launch: too many threads", C_RED);
    }
}
static u64 s_next_tick; /* when the clock next changes */
static u32 s_cpu;       /* percent busy over the last second */
static struct {
    Rect r;
    Window *w;
} s_slot[32]; /* w NULL = the menu button */
static int s_nslots;

typedef struct TaskbarCfg {
    u8 clock_24h;
    u8 show_seconds;
    u8 show_date;
    u8 show_cpu;
    u8 show_mem;
    u8 show_net;
    u8 show_audio;
    u8 show_screenshot;
    u8 show_record;
    u8 petra_ai;
    u8 petra_ai_autostart;
} TaskbarCfg;

static TaskbarCfg s_tb_cfg = {1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0};
static int s_tb_cfg_loading;
static int s_tb_cfg_again;

static void tb_cfg_defaults(TaskbarCfg *c)
{
    c->clock_24h = 1;
    c->show_seconds = 0;
    c->show_date = 1;
    c->show_cpu = 0;
    c->show_mem = 0;
    c->show_net = 1;
    c->show_audio = 1;
    c->show_screenshot = 0;
    c->show_record = 0;
    c->petra_ai = 1;
    c->petra_ai_autostart = 0;
}

static void tb_cfg_parse(TaskbarCfg *c, const char *buf, i64 sz)
{
    i64 pos = 0;

    if (sz >= 3 && (u8)buf[0] == 0xEF && (u8)buf[1] == 0xBB && (u8)buf[2] == 0xBF) {
        pos = 3;
    }

    while (pos < sz) {
        i64 start = pos;
        while (pos < sz && buf[pos] != '\r' && buf[pos] != '\n') {
            pos++;
        }
        i64 end = pos;
        while (pos < sz && (buf[pos] == '\r' || buf[pos] == '\n')) {
            pos++;
        }
        while (start < end && (buf[start] == ' ' || buf[start] == '\t')) {
            start++;
        }
        while (end > start && (buf[end - 1] == ' ' || buf[end - 1] == '\t')) {
            end--;
        }

        if (start >= end || buf[start] == '#') {
            continue;
        }

        const char *s = buf + start;
        usize len = (usize)(end - start);
        const char *eq = NULL;
        for (usize i = 0; i < len; i++) {
            if (s[i] == '=') {
                eq = s + i;
                break;
            }
        }

        if (!eq) {
            continue;
        }

        usize klen = (usize)(eq - s);
        const char *v = eq + 1;
        usize vlen = (usize)((s + len) - v);
        while (klen > 0 && (s[klen - 1] == ' ' || s[klen - 1] == '\t')) {
            klen--;
        }
        while (vlen > 0 && (*v == ' ' || *v == '\t')) {
            v++;
            vlen--;
        }
        u8 bval =
            (vlen > 0 && (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y'))
                ? 1
                : 0;

        if (klen == 9 && !kstrnicmp(s, "clock_24h", 9)) {
            c->clock_24h = bval;
        } else if (klen == 12 && !kstrnicmp(s, "show_seconds", 12)) {
            c->show_seconds = bval;
        } else if (klen == 9 && !kstrnicmp(s, "show_date", 9)) {
            c->show_date = bval;
        } else if (klen == 8 && !kstrnicmp(s, "show_cpu", 8)) {
            c->show_cpu = bval;
        } else if (klen == 8 && !kstrnicmp(s, "show_mem", 8)) {
            c->show_mem = bval;
        } else if (klen == 8 && !kstrnicmp(s, "show_net", 8)) {
            c->show_net = bval;
        } else if (klen == 10 && !kstrnicmp(s, "show_audio", 10)) {
            c->show_audio = bval;
        } else if (klen == 15 && !kstrnicmp(s, "show_screenshot", 15)) {
            c->show_screenshot = bval;
        } else if (klen == 11 && !kstrnicmp(s, "show_record", 11)) {
            c->show_record = bval;
        } else if (klen == 8 && !kstrnicmp(s, "petra_ai", 8)) {
            c->petra_ai = bval;
        } else if (klen == 18 && !kstrnicmp(s, "petra_ai_autostart", 18)) {
            c->petra_ai_autostart = bval;
        }
    }
}

static void tb_cfg_reload_thread(void *arg)
{
    (void)arg;
    /* CFG-7: coalesce concurrent reload requests via s_tb_cfg_again so none are dropped. */
    for (;;) {
        s_tb_cfg_again = 0;
        TaskbarCfg cfg;
        tb_cfg_defaults(&cfg);

        if (fs_mounted()) {
            char buf[1024];

            i64 sz = vfs_read_file("C:\\PetraOS\\config\\taskbar.cfg", buf, sizeof(buf) - 1);
            if (sz > 0) {
                buf[sz] = 0;
                tb_cfg_parse(&cfg, buf, sz);
            }

            sz = vfs_read_file("C:\\Home\\.petra\\taskbar.cfg", buf, sizeof(buf) - 1);
            if (sz > 0) {
                buf[sz] = 0;
                tb_cfg_parse(&cfg, buf, sz);
            }
        }

        s_tb_cfg = cfg;
        s_ai_off = !cfg.petra_ai;
        panel_changed();
        static u8 booted; /* the settings of the start decide, not a later change */

        if (!booted && fs_mounted()) {
            booted = 1;

            if (cfg.petra_ai && cfg.petra_ai_autostart) {
                menu_launch_app("C:\\PetraOS\\system\\ai.exe", "--daemon --quiet --preload",
                                "Petra AI", 1);
            }
        }

        if (!s_tb_cfg_again) {
            break;
        }
    }
    s_tb_cfg_loading = 0;
    thread_exit();
}

void desktop_reload_taskbar_cfg(void)
{
    if (!fs_mounted()) {
        return;
    }

    if (s_tb_cfg_loading) {
        s_tb_cfg_again = 1;
        return;
    }

    s_tb_cfg_loading = 1;
    s_tb_cfg_again = 0;

    if (!thread_create("tbcfg", tb_cfg_reload_thread, NULL, NULL, as_kernel(), 0)) {
        s_tb_cfg_loading = 0;
    }
}

void desktop_reload_apps_cfg(void) { menu_cfg_reload_async(); }

#include "desktop_status.inl"

void desktop_audio_changed(void)
{
    if (s_status_pop) {
        status_pop_draw();
    }

    if (s_panel) {
        panel_changed();
    }
}

static void gui_dev_status(void)
{
    char text[448], st[360];
    dev_status_text(st, sizeof st);
    ksnprintf(text, sizeof text, "%s\nRight-click Dev Mode or run 'dev off' to stop.", st);
    dlg_open("Dev Mode", text, 0, NULL, 0);
}

static void panel_changed(void)
{
    s_panel_dirty = 1;
    wm_request_frame();
}

void desktop_windows_changed(void)
{
    if (s_panel) {
        panel_changed();
    }
}

u64 desktop_next_wake(void)
{
    u64 w = s_next_tick;
    if (s_toast_until && s_toast_until < w) {
        w = s_toast_until;
    }

    if (s_shot_flash_until && s_shot_flash_until < w) {
        w = s_shot_flash_until;
    }

    return w;
}

typedef struct PinnedApp {
    const char *label;
    const char *exe;
    int is_terminal;
} PinnedApp;

static const PinnedApp k_pin_apps[MAX_PIN_APPS] = {
    {"Terminal", "", 1},
    {"Files", "C:\\PetraOS\\system\\files.exe", 0},
    {"Browser", "C:\\PetraOS\\system\\browser.exe", 0},
    {"Edit", "C:\\PetraOS\\system\\edit.exe", 0},
    {"Petra AI", CHAT_EXE, 0},
};

static void pin_launch(int idx, int injected)
{
    if (idx < 0 || idx >= s_pin_count) {
        return;
    }

    const PinnedApp *p = &k_pin_apps[idx];
    if (p->is_terminal) {
        desktop_open_terminal();
        return;
    }

    if (s_menu_cfg_loaded) {
        for (int i = 0; i < s_menu_cfg_count; i++) {
            if (kstricmp(s_menu_cfg_cache[i].label, p->label) == 0) {
                if (s_menu_cfg_cache[i].action == ACT_TERMINAL) {
                    desktop_open_terminal();
                } else {
                    menu_launch_app(s_menu_cfg_cache[i].path, s_menu_cfg_cache[i].args, p->label,
                                    injected);
                }

                return;
            }
        }
    }

    menu_launch_app(p->exe, "", p->label, injected);
}

static void panel_draw(void)
{
    if (!s_panel) {
        return;
    }

    static const char *const days[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                           "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    Surface s = wm_client(s_panel);
    i32 W = s.w, H = s.h;
    i32 ty = (H - font_ui.height) / 2;
    i32 ty_b = (H - font_ui_bold.height) / 2;
    i32 ty_s = (H - font_ui_sm.height) / 2;
    char buf[64];
    gfx_vgrad(&s, NULL, rect(0, 1, W, H), 0x161724, C_CRUST);
    gfx_fill(&s, NULL, rect(0, 0, W, 1), 0x3C3F59); /* subtle glass top rim */
    s_nslots = 0;

    /* Compact circular PetraOS launcher button */
    Rect b = rect(8, 5, 36, H - 5);

    if (s_menu || s_panel_hover == 0) {
        gfx_round(&s, NULL, b, 7, s_menu ? C_SURFACE0 : 0x25273B);
        gfx_round_frame(&s, NULL, b, 7, s_menu ? C_BLUE : 0x444762);
    }

    gfx_round(&s, NULL, rect_wh(b.x0 + 7, H / 2 - 7, 14, 14), 7, C_BLUE);
    gfx_round(&s, NULL, rect_wh(b.x0 + 11, H / 2 - 3, 6, 6), 3, C_CRUST);
    gfx_round(&s, NULL, rect_wh(b.x0 + 13, H / 2 - 1, 2, 2), 1, C_LAVENDER);
    s_slot[s_nslots].r = b;
    s_slot[s_nslots++].w = NULL;

    /* Pinned quick-launch icons */
    s_pin_count = s_ai_off ? (MAX_PIN_APPS - 1) : MAX_PIN_APPS;
    i32 px = b.x1 + 6;
    for (int i = 0; i < s_pin_count; i++) {
        Rect pr = rect(px, 5, px + 28, H - 5);
        s_pin_rects[i] = pr;

        int hov = (s_pin_hover == i);
        if (hov) {
            gfx_round(&s, NULL, pr, 7, 0x25273B);
            gfx_round_frame(&s, NULL, pr, 7, 0x3A3D56);
        }

        draw_app_icon(&s, pr.x0 + 8, H / 2 - 6, k_pin_apps[i].label, hov ? C_TEXT : C_SUBTEXT);
        px += 32;
    }

    /* Subtle divider between pinned icons and window list */
    i32 left_div = px + 2;
    gfx_fill(&s, NULL, rect(left_div, 9, left_div + 1, H - 9), C_SURFACE0);

    /* Right status cluster: [Net] [Audio] [Date  Time] */
    u32 y, mo, d, wd, t = rtc_seconds_today();
    rtc_date(&y, &mo, &d, &wd);
    char tbuf[20], dbuf[24];
    int tn;
    u32 hh = t / 3600u, mm = (t / 60u) % 60u, ss = t % 60u;

    if (s_tb_cfg.clock_24h) {
        if (s_tb_cfg.show_seconds) {
            tn = ksnprintf(tbuf, sizeof tbuf, "%02u:%02u:%02u", hh, mm, ss);
        } else {
            tn = ksnprintf(tbuf, sizeof tbuf, "%02u:%02u", hh, mm);
        }
    } else {
        const char *ampm = hh >= 12u ? "PM" : "AM";

        u32 h12 = hh % 12u;
        if (!h12) {
            h12 = 12u;
        }

        if (s_tb_cfg.show_seconds) {
            tn = ksnprintf(tbuf, sizeof tbuf, "%u:%02u:%02u %s", h12, mm, ss, ampm);
        } else {
            tn = ksnprintf(tbuf, sizeof tbuf, "%u:%02u %s", h12, mm, ampm);
        }
    }

    i32 tw_time = gfx_text_w(&font_ui_bold, tbuf, tn);
    int dn = 0;
    i32 tw_date = 0;

    if (s_tb_cfg.show_date) {
        dn = ksnprintf(dbuf, sizeof dbuf, "%s %u %s", days[wd % 7], d, months[(mo + 11) % 12]);
        tw_date = gfx_text_w(&font_ui, dbuf, dn);
    }

    i32 clk_w = tw_time + (s_tb_cfg.show_date ? (8 + tw_date) : 0);
    i32 st_x1 = W - 8;
    i32 st_content_w = clk_w;

    if (s_tb_cfg.show_audio) {
        st_content_w += 14 + 12;
    }

    if (s_tb_cfg.show_net) {
        st_content_w += 14 + 12;
    }

    i32 st_x0 = st_x1 - st_content_w - 16;
    s_status_rect = rect(st_x0, 4, st_x1, H - 4);
    u32 st_bg = s_status_pop ? C_SURFACE0 : s_status_hover ? 0x25273B : 0x161724;

    if (s_status_pop || s_status_hover) {
        gfx_round(&s, NULL, s_status_rect, 7, st_bg);
        gfx_round_frame(&s, NULL, s_status_rect, 7, s_status_pop ? 0x4E526E : 0x3A3D56);
    }

    i32 sx = st_x1 - 8 - tw_time;
    gfx_text(&s, NULL, sx, ty_b, &font_ui_bold, tbuf, tn, C_TEXT, -1);

    if (s_tb_cfg.show_date) {
        sx -= 8 + tw_date;
        gfx_text(&s, NULL, sx, ty, &font_ui, dbuf, dn, C_SUBTEXT, -1);
    }

    s_clock_rect = rect(sx - 4, 4, st_x1, H - 4);

    if (s_tb_cfg.show_audio) {
        int has_dev = audio_has_device();
        u32 vol = audio_get_master_vol();
        int muted = audio_get_master_mute();
        sx -= 12 + 14;
        s_vol_rect = rect(sx - 4, 4, sx + 18, H - 4);
        u32 ic = !has_dev ? C_OVERLAY0
                 : muted  ? C_RED
                          : ((s_status_pop || s_status_hover) ? C_TEXT : C_SUBTEXT);
        draw_speaker_icon(&s, sx, H / 2 - 5, vol, muted, has_dev, ic);
    } else {
        s_vol_rect = rect(0, 0, 0, 0);
    }

    if (s_tb_cfg.show_net) {
        NetSummary ns;
        net_summary(&ns);
        sx -= 12 + 14;
        s_net_rect = rect(sx - 4, 4, sx + 18, H - 4);
        u32 up_col = (s_status_pop || s_status_hover) ? C_TEXT : C_SUBTEXT;
        draw_net_icon(&s, sx, H / 2 - 5, &ns, st_bg, up_col);
    } else {
        s_net_rect = rect(0, 0, 0, 0);
    }

    i32 x = st_x0;

    /* Optional Memory readout (enabled in Settings -> Taskbar) */
    if (s_tb_cfg.show_mem) {
        u64 used_mb = (mm_total_pages() - mm_free_pages()) / 256ull;
        int mn = fmt_mem_used(used_mb, buf, sizeof buf);
        i32 mw = gfx_text_w(&font_ui_sm, buf, mn) + 12;
        x -= 6 + mw;
        s_mem_rect = rect(x, 5, x + mw, H - 5);

        if (s_mem_hover) {
            gfx_round(&s, NULL, s_mem_rect, 7, 0x25273B);
            gfx_round_frame(&s, NULL, s_mem_rect, 7, 0x3A3D56);
        }

        gfx_text(&s, NULL, x + 6, ty_s, &font_ui_sm, buf, mn, s_mem_hover ? C_TEXT : C_SUBTEXT, -1);
    } else {
        s_mem_rect = rect(0, 0, 0, 0);
        s_mem_hover = 0;
    }

    /* Optional CPU readout (enabled in Settings -> Taskbar) */
    if (s_tb_cfg.show_cpu) {
        u32 cpu_col = s_cpu >= 80u   ? C_RED
                      : s_cpu >= 50u ? C_PEACH
                                     : (s_cpu_hover ? C_TEXT : C_SUBTEXT);
        int cn = ksnprintf(buf, sizeof buf, "CPU %u%%", s_cpu);
        i32 cw = gfx_text_w(&font_ui_sm, buf, cn) + 12;
        x -= 4 + cw;
        s_cpu_rect = rect(x, 5, x + cw, H - 5);

        if (s_cpu_hover) {
            gfx_round(&s, NULL, s_cpu_rect, 7, 0x25273B);
            gfx_round_frame(&s, NULL, s_cpu_rect, 7, 0x3A3D56);
        }

        gfx_text(&s, NULL, x + 6, ty_s, &font_ui_sm, buf, cn, cpu_col, -1);
    } else {
        s_cpu_rect = rect(0, 0, 0, 0);
        s_cpu_hover = 0;
    }

    /* Optional standalone Screenshot button (when enabled in Settings -> Taskbar) */
    if (s_tb_cfg.show_screenshot) {
        i32 sw = 28;
        x -= 6 + sw;
        s_shot_rect = rect(x, 5, x + sw, H - 5);

        int flash = s_shot_flash_until && g_ticks < s_shot_flash_until;
        if (flash || s_shot_hover) {
            gfx_round(&s, NULL, s_shot_rect, 7, flash ? 0x23382E : 0x25273B);
            gfx_round_frame(&s, NULL, s_shot_rect, 7, flash ? C_GREEN : 0x3A3D56);
        }

        draw_camera_icon(&s, x + 7, H / 2 - 5, flash ? C_GREEN : s_shot_hover ? C_TEXT : C_SUBTEXT);
    } else {
        s_shot_rect = rect(0, 0, 0, 0);
        s_shot_hover = 0;
    }

    /* Transient Recording pill (always shown while recording) or optional Record button */
    if (s_rec_active || s_tb_cfg.show_record) {
        if (s_rec_active) {
            char rtxt[16];
            int rn = ksnprintf(rtxt, sizeof rtxt, "%02u:%02u", (s_rec_elapsed_sec / 60u) % 100u,
                               s_rec_elapsed_sec % 60u);
            i32 rw = 20 + gfx_text_w(&font_ui_sm, rtxt, rn) + 8;
            x -= 8 + rw;
            s_rec_rect = rect(x, 5, x + rw, H - 5);

            if (s_rec_hover) {
                gfx_round(&s, NULL, s_rec_rect, 7, 0x3A1A25);
                gfx_round_frame(&s, NULL, s_rec_rect, 7, C_RED);
            }

            u32 dot_col = ((g_ticks / (HZ / 2)) & 1u) ? C_RED : 0xF5A9B8;
            gfx_round(&s, NULL, rect_wh(x + 7, H / 2 - 3, 7, 7), 3, dot_col);
            gfx_text(&s, NULL, x + 19, ty_s, &font_ui_sm, rtxt, rn, C_TEXT, -1);
        } else {
            i32 rw = 28;
            x -= 6 + rw;
            s_rec_rect = rect(x, 5, x + rw, H - 5);

            if (s_rec_hover) {
                gfx_round(&s, NULL, s_rec_rect, 7, 0x25273B);
                gfx_round_frame(&s, NULL, s_rec_rect, 7, C_RED);
            }

            gfx_ellipse(&s, NULL, rect_wh(x + 8, H / 2 - 6, 12, 12), 0, 0,
                        s_rec_hover ? C_RED : C_SUBTEXT, 1);
            gfx_round(&s, NULL, rect_wh(x + 11, H / 2 - 3, 6, 6), 3, C_RED);
        }
    } else {
        s_rec_rect = rect(0, 0, 0, 0);
        s_rec_hover = 0;
    }

    /* Transient Dev Mode pill (only while Dev Mode is active) */
    if (dev_is_on()) {
        const char *lbl = "Dev Mode";
        i32 pw = 20 + gfx_text_w(&font_ui_sm, lbl, 8) + 8;
        x -= 8 + pw;
        s_dev_rect = rect(x, 5, x + pw, H - 5);

        if (s_dev_hover) {
            gfx_round(&s, NULL, s_dev_rect, 7, 0x322920);
            gfx_round_frame(&s, NULL, s_dev_rect, 7, C_PEACH);
        }

        gfx_round(&s, NULL, rect_wh(x + 7, H / 2 - 3, 7, 7), 3, C_PEACH);
        gfx_text(&s, NULL, x + 19, ty_s, &font_ui_sm, lbl, 8, C_TEXT, -1);
    } else {
        s_dev_rect = rect(0, 0, 0, 0);
        s_dev_hover = 0;
    }

    /* Transient TX sandbox pills (only while active or pending review) */
    if (!privacy_tx_enabled()) {
        if (s_tx_pop) {
            tx_pop_close();
        }

        s_tx_count = 0;
    } else {
        s_tx_count = tx_desktop_summary(s_tx_items, MAX_TX_PILLS);
    }

    for (int ti = 0; ti < s_tx_count; ti++) {
        const TxDesktopItem *it = &s_tx_items[ti];
        char ttxt[40];
        int tlen;

        if (it->running) {
            tlen = ksnprintf(ttxt, sizeof ttxt, "TX#%u running", it->id);
        } else {
            int total = it->created + it->modified + it->deleted;
            if (total == 1) {
                tlen = ksnprintf(ttxt, sizeof ttxt, "1 change to review");
            } else if (total > 1) {
                tlen = ksnprintf(ttxt, sizeof ttxt, "%d changes to review", total);
            } else {
                tlen = ksnprintf(ttxt, sizeof ttxt, "TX#%u ready", it->id);
            }
        }

        i32 tw = 20 + gfx_text_w(&font_ui_sm, ttxt, tlen) + 8;
        x -= 8 + tw;
        s_tx_rects[ti] = rect(x, 5, x + tw, H - 5);
        u32 dot = it->running ? C_MAUVE : C_GREEN;

        if (s_tx_hover == ti) {
            gfx_round(&s, NULL, s_tx_rects[ti], 7, it->running ? 0x2A203A : 0x1D3227);
            gfx_round_frame(&s, NULL, s_tx_rects[ti], 7, dot);
        }

        gfx_round(&s, NULL, rect_wh(x + 7, H / 2 - 3, 7, 7), 3, dot);
        gfx_text(&s, NULL, x + 19, ty_s, &font_ui_sm, ttxt, tlen, C_TEXT, -1);
    }

    /* Window list: keep current PetraOS selected-window coloration, shrink titles -> icons -> N
     * more */
    s_more_rect = rect(0, 0, 0, 0);
    i32 left = left_div + 10, avail = x - 12 - left;
    Window *wins[MAX_WIN];
    int count = 0;
    for (Window *w = wm_next(NULL); w && count < MAX_WIN; w = wm_next(w)) {
        if (w->visible && !(w->flags & (WF_NOLIST | WF_NOFOCUS))) {
            wins[count++] = w;
        }
    }

    const i32 icon_w = 30;
    if (count > 0 && avail >= icon_w) {
        Window *fw = wm_focused();
        int fidx = -1;
        for (int i = 0; i < count; i++) {
            if (wins[i] == fw) {
                fidx = i;
                break;
            }
        }

        int slot_cap = (int)ARRAY_LEN(s_slot) - s_nslots;
        int compact = (avail / count < 56) ? 1 : 0;
        int show_n = count;
        int overflow = 0;
        i32 ov_w = 0;
        i32 bw = 0, focus_w = 0;

        if (!compact && count <= slot_cap) {
            bw = avail / count;
            if (bw > 196) {
                bw = 196;
            }
        } else {
            compact = 1;
            focus_w = (fidx >= 0 && avail >= 140) ? 132 : icon_w;
            i32 other_avail = avail - (fidx >= 0 ? focus_w : 0);
            int max_other = other_avail > 0 ? other_avail / icon_w : 0;

            int fit = (fidx >= 0 ? 1 : 0) + max_other;
            if (fit > slot_cap) {
                fit = slot_cap;
            }

            if (fit < count) {
                ov_w = 56;

                other_avail = avail - ov_w - (fidx >= 0 ? focus_w : 0);
                if (other_avail < 0 && fidx >= 0) {
                    focus_w = icon_w;
                    other_avail = avail - ov_w - focus_w;
                }

                if (other_avail < 0) {
                    ov_w = 0;
                    other_avail = avail - (fidx >= 0 ? focus_w : 0);
                }

                max_other = other_avail > 0 ? other_avail / icon_w : 0;

                fit = (fidx >= 0 ? 1 : 0) + max_other;
                if (fit < 1) {
                    fit = 1;
                    ov_w = 0;
                }

                if (fit > slot_cap) {
                    fit = slot_cap;
                }

                if (fit > count) {
                    fit = count;
                }

                show_n = fit;
                overflow = count - show_n;

                if (fidx >= show_n && show_n > 0) {
                    wins[show_n - 1] = fw;
                    fidx = show_n - 1;
                }
            }
        }

        for (int i = 0; i < show_n; i++) {
            Window *w = wins[i];
            int focus = (w == fw);
            i32 slot_w = compact ? (focus ? focus_w : icon_w) : bw;
            i32 gap = slot_w >= 46 ? 6 : 4;
            Rect r = rect(left, 5, left + slot_w - gap, H - 5);
            i32 pw = r.x1 - r.x0;
            int hover = (s_panel_hover == s_nslots);
            u32 accent = app_accent(w->title);

            if (focus) {
                gfx_round(&s, NULL, r, 7, C_SURFACE0);
                gfx_round_frame(&s, NULL, r, 7, 0x4E526E);
            } else if (hover) {
                gfx_round(&s, NULL, r, 7, 0x25273B);
                gfx_round_frame(&s, NULL, r, 7, 0x3A3D56);
            }

            i32 cx = (r.x0 + r.x1) / 2;

            if (focus) {
                i32 hw = pw >= 36 ? 11 : (pw / 2 - 4);
                if (hw < 3) {
                    hw = 3;
                }

                gfx_round(&s, NULL, rect(cx - hw, H - 3, cx + hw, H - 1), 1, C_BLUE);
            } else if (!w->minimized) {
                u32 dot_c = pw < 46 ? accent : C_OVERLAY0;
                gfx_round(&s, NULL, rect(cx - 2, H - 3, cx + 2, H - 1), 1, dot_c);
            }

            if (pw >= 46) {
                draw_app_icon(&s, r.x0 + 8, (r.y0 + r.y1 - 12) / 2, w->title,
                              w->minimized ? C_OVERLAY0 : accent);
                i32 text_x = r.x0 + 26, avail_px = r.x1 - 8 - text_x;
                i32 len = (i32)kstrlen(w->title);
                u32 tc = focus ? C_TEXT : hover ? C_TEXT : w->minimized ? C_OVERLAY0 : C_SUBTEXT;

                if (avail_px > 0) {
                    if (gfx_text_w(&font_ui, w->title, len) <= avail_px) {
                        gfx_text(&s, NULL, text_x, ty, &font_ui, w->title, len, tc, -1);
                    } else {
                        i32 dots_w = gfx_text_w(&font_ui, "..", 2);
                        i32 show = gfx_text_fit(&font_ui, w->title, len,
                                                avail_px > dots_w ? avail_px - dots_w : 0);
                        i32 tx = gfx_text(&s, NULL, text_x, ty, &font_ui, w->title, show, tc, -1);

                        if (avail_px >= dots_w) {
                            gfx_text(&s, NULL, tx, ty, &font_ui, "..", 2, C_OVERLAY0, -1);
                        }
                    }
                }
            } else {
                draw_app_icon(&s, r.x0 + (pw - 12) / 2, (r.y0 + r.y1 - 12) / 2, w->title,
                              w->minimized ? C_OVERLAY0 : accent);
            }

            s_slot[s_nslots].r = r;
            s_slot[s_nslots++].w = w;
            left += slot_w;
        }

        if (overflow > 0 && ov_w > 0) {
            char obuf[20];
            int on = ksnprintf(obuf, sizeof obuf, "%d more", overflow);
            i32 ow = gfx_text_w(&font_ui_sm, obuf, on) + 12;
            s_more_rect = rect(left + 2, 5, left + 2 + ow, H - 5);

            if (s_more_hover) {
                gfx_round(&s, NULL, s_more_rect, 7, 0x25273B);
                gfx_round_frame(&s, NULL, s_more_rect, 7, 0x3A3D56);
            }

            gfx_text(&s, NULL, s_more_rect.x0 + 6, ty_s, &font_ui_sm, obuf, on,
                     s_more_hover ? C_TEXT : C_SUBTEXT, -1);
        }
    }

    wm_damage_all(s_panel);
}

static void panel_event(Window *w, const WmEvent *e)
{
    (void)w;
    int hit = -1, phov = -1, txhov = -1;
    int sthov = 0, shov = 0, rhov = 0, dhov = 0, cpuhov = 0, memhov = 0, mhov = 0;

    for (int i = 0; i < s_nslots; i++) {
        if (rect_has(s_slot[i].r, e->x, e->y)) {
            hit = i;
        }
    }

    for (int i = 0; i < s_pin_count; i++) {
        if (rect_has(s_pin_rects[i], e->x, e->y)) {
            phov = i;
        }
    }

    for (int i = 0; i < s_tx_count; i++) {
        if (rect_has(s_tx_rects[i], e->x, e->y)) {
            txhov = i;
        }
    }

    if (rect_has(s_status_rect, e->x, e->y)) {
        sthov = 1;
    }

    if (rect_has(s_shot_rect, e->x, e->y)) {
        shov = 1;
    }

    if (rect_has(s_rec_rect, e->x, e->y)) {
        rhov = 1;
    }

    if (rect_has(s_dev_rect, e->x, e->y)) {
        dhov = 1;
    }

    if (rect_has(s_cpu_rect, e->x, e->y)) {
        cpuhov = 1;
    }

    if (rect_has(s_mem_rect, e->x, e->y)) {
        memhov = 1;
    }

    if (rect_has(s_more_rect, e->x, e->y)) {
        mhov = 1;
    }

    switch (e->type) {
    case WE_MOUSE_LEAVE:
        hit = -1;
        phov = -1;
        txhov = -1;
        sthov = 0;
        shov = 0;
        rhov = 0;
        dhov = 0;
        cpuhov = 0;
        memhov = 0;
        mhov = 0; /* fall through */
    case WE_MOUSE_MOVE:
        if (hit != s_panel_hover || phov != s_pin_hover || sthov != s_status_hover ||
            shov != s_shot_hover || rhov != s_rec_hover || dhov != s_dev_hover ||
            txhov != s_tx_hover || cpuhov != s_cpu_hover || memhov != s_mem_hover ||
            mhov != s_more_hover) {
            s_panel_hover = hit;
            s_pin_hover = phov;
            s_status_hover = sthov;
            s_shot_hover = shov;
            s_rec_hover = rhov;
            s_dev_hover = dhov;
            s_tx_hover = txhov;
            s_cpu_hover = cpuhov;
            s_mem_hover = memhov;
            s_more_hover = mhov;
            panel_changed();
        }

        break;
    case WE_MOUSE_WHEEL:
        if (sthov && audio_has_device()) {
            i32 cur = (i32)audio_get_master_vol();
            cur += e->button * 5;

            if (cur < 0) {
                cur = 0;
            }

            if (cur > 100) {
                cur = 100;
            }

            if (e->button > 0 && audio_get_master_mute()) {
                audio_set_master_mute(0);
            }

            audio_set_master_vol((u32)cur);
            desktop_save_audio_cfg();
        }

        break;
    case WE_MOUSE_DOWN:
        if (e->button == 1) {
            if (rect_has(s_vol_rect, e->x, e->y)) {
                if (audio_has_device()) {
                    audio_set_master_mute(!audio_get_master_mute());
                    desktop_save_audio_cfg();
                }
            } else if (rect_has(s_net_rect, e->x, e->y)) {
                NetSummary ns;
                net_summary(&ns);
                menu_launch_app("C:\\PetraOS\\system\\settings.exe",
                                net_is_wifi(&ns) ? "--wifi" : "--network", "Settings", e->injected);
            } else if (rect_has(s_clock_rect, e->x, e->y)) {
                menu_launch_app("C:\\PetraOS\\system\\settings.exe", "--taskbar", "Settings",
                                e->injected);
            } else if (dhov) {
                dev_request_stop();
                desktop_toast("Dev Mode stopped", C_PEACH);
            }

            break;
        }

        if (e->button != 0) {
            break;
        }

        if (sthov) {
            status_pop_toggle();
            break;
        }

        if (cpuhov || memhov) {
            menu_launch_app("C:\\PetraOS\\system\\monitor.exe", "", "Resource Monitor",
                            e->injected);
            break;
        }

        if (dhov) {
            gui_dev_status();
            break;
        }

        if (txhov >= 0 && txhov < s_tx_count) {
            i32 ax = (s_tx_rects[txhov].x0 + s_tx_rects[txhov].x1) / 2;
            tx_pop_open(s_tx_items[txhov].id, ax, e->injected);
            break;
        }

        if (shov) {
            int had_pop = (s_menu != NULL || s_status_pop != NULL);
            menu_close();
            status_pop_close();

            if (had_pop) {
                s_shot_defer = 2;
                wm_request_frame();
            } else {
                desktop_screenshot();
            }

            break;
        }

        if (rhov) {
            desktop_toggle_record(0);
            break;
        }

        if (mhov) {
            desktop_toggle_palette();
            break;
        }

        if (phov >= 0) {
            pin_launch(phov, e->injected);
            break;
        }

        if (hit < 0) {
            break;
        }

        if (!s_slot[hit].w) {
            desktop_toggle_menu_ex(e->injected);
        } else if (s_slot[hit].w == wm_focused()) {
            wm_minimize(s_slot[hit].w);
        } else {
            wm_focus(s_slot[hit].w);
        }

        break;
    }
}

/* Called by the window manager before it composes a frame. */
void desktop_frame(void)
{
    static u64 last_tick, last_idle;

    if (!s_menu_cfg_boot_kick && fs_mounted()) {
        s_menu_cfg_boot_kick = 1;
        menu_cfg_reload_async();
        desktop_reload_taskbar_cfg();
    }

    if (s_shot_defer > 0) {
        if (--s_shot_defer == 0) {
            desktop_screenshot();
        } else {
            wm_request_frame();
        }
    }

    if (s_toast && s_toast_until && g_ticks >= s_toast_until) {
        toast_close();
    }

    if (s_shot_flash_until && g_ticks >= s_shot_flash_until) {
        s_shot_flash_until = 0;
        s_panel_dirty = 1;
    }

    if (s_term_dirty) {
        s_term_dirty = 0;
        for (int i = 0; i < MAX_CONSOLES; i++) {
            Term *t = &s_terms[i];
            Rect d;

            if (!t->w) {
                continue;
            }

            int prev = con_select(i);

            if (con_flush(&d)) {
                wm_damage(t->w, rect_move(d, TERM_PAD_X, TERM_PAD_Y));
                term_draw_chrome(t);
            }

            con_select(prev);
        }
    }

    if (g_ticks >= s_next_tick) {
        u64 dt = g_ticks - last_tick, idle = g_idle_ticks - last_idle;
        if (dt) {
            s_cpu = (u32)(idle >= dt ? 0 : 100 - idle * 100 / dt);
        }

        last_tick = g_ticks;
        last_idle = g_idle_ticks;
        s_next_tick = (g_ticks / HZ + 1) * HZ;
        s_panel_dirty = 1;

        if (s_status_pop) {
            status_pop_draw();
        }
    }

    if (s_panel_dirty) {
        s_panel_dirty = 0;

        if (s_panel) {
            panel_draw();
        }
    }
}

void desktop_init(void)
{
    if (!gfx_alloc(&s_wall, g_scr_w, g_scr_h)) {
        panic("no memory for the desktop");
    }

    desktop_draw_wallpaper(&s_wall);

    if (g_installer_mode) {
        return;
    }

    s_panel = wm_create("panel", 0, g_scr_h - PANEL_H, g_scr_w, PANEL_H,
                        WF_SYSTEM_PANEL | WF_TOPMOST | WF_NOFOCUS | WF_NOLIST | WF_GLASS,
                        panel_event, NULL, NULL);
    if (!s_panel) {
        panic("cannot create the panel");
    }

    wm_show(s_panel, 1);

    if (!term_window(0)) {
        panic("cannot create the terminal");
    }

    term_show(&s_terms[0]);

    if (fs_mounted()) {
        s_menu_cfg_boot_kick = 1;
        menu_cfg_reload_async();
        desktop_reload_taskbar_cfg();
    }

    panel_changed();
}

void desktop_on_resize(i32 w, i32 h)
{
    if (w < 640 || h < 480) {
        return;
    }

    if (s_menu) {
        menu_close();
    }

    if (s_tx_pop) {
        tx_pop_close();
    }

    status_pop_close();

    if (s_pal) {
        pal_close();
    }

    Surface nw;
    memset(&nw, 0, sizeof nw);

    if (gfx_alloc(&nw, w, h)) {
        gfx_free(&s_wall);
        s_wall = nw;
        desktop_draw_wallpaper(&s_wall);
    }

    if (s_panel) {
        wm_move(s_panel, 0, h - PANEL_H);
        wm_resize(s_panel, w, PANEL_H);
        s_panel_dirty = 1;
        panel_draw();
    }
}

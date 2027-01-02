/* images.c - image viewer. Shows PNG, JPEG, BMP, GIF (first picture), PPM and
   PGM files; the decoders are in imgdec.h, imgpng.h and imgjpeg.h.

   images <file>            open the file in a window
   images                   open the newest picture of C:\screenshots, if any
   images --info <file>...  no window: print format, size and a check sum of
                            the decoded pixels of each file; exit code 1 if a
                            file cannot be decoded

   The picture is first shown whole ("Fit": as large as fits, never above
   100%). Toolbar: previous / next picture of the same folder, Fit, 1:1,
   zoom out, zoom in. Mouse: wheel zooms at the pointer, dragging moves a
   picture that is larger than the window. Keys: Left/Right (also PgUp/PgDn,
   Backspace/Space) previous/next, Home/End first/last, + and - zoom, 0 or F
   fit, 1 for 100%, Up/Down move, Esc close.

   Below 100% every screen pixel is the average of the picture pixels it
   covers (computed once per zoom step, kept in g_small); at 100% and above
   picture pixels are repeated, so single pixels stay sharp. Transparent parts
   show a checkerboard. */
#include "ui.h"
#include "imgdec.h"
#include "imgpng.h"
#include "imgjpeg.h"

#define CLIENT_W       860
#define CLIENT_H       620
#define TB_H           44 /* toolbar height; the picture area starts below it */
#define BTN_Y          8
#define BTN_H          28
#define ZOOM_ONE       65536 /* zoom is screen pixels per picture pixel, 16.16 */
#define MAX_FILES      1024  /* pictures of one folder that Previous/Next know */
#define NAME_BYTES     (40 * 1024)
#define MAX_FILE_BYTES (512u << 20)

#define BG_PIXEL 0xFF11111Bu /* C_CRUST as a pixel */
#define CHECK_A  0x313244u   /* C_SURFACE0, C_SURFACE1: the checkerboard */
#define CHECK_B  0x45475Au

#define WM_OPEN_INIT (WM_APP + 1)
#define MAX_MIPS     8

typedef struct MipLevel {
    U32 *px;
    int w, h;
} MipLevel;

enum { ID_PREV = 1, ID_NEXT, ID_FIT, ID_ONE, ID_OUT, ID_IN };

static HWND g_hwnd;
static HFONT g_font;
static int g_char_w = 8, g_char_h = 16;

static Image g_img;                  /* px NULL: nothing to show (see g_err) */
static char g_dir[300], g_name[260]; /* the open file: folder and name */
static char g_err[200];              /* why g_name cannot be shown; "" if it can */
static char g_names[NAME_BYTES];     /* the pictures of g_dir, sorted by name */
static U16 g_off[MAX_FILES];         /* start of each name in g_names */
static int g_nfiles, g_cur = -1;     /* g_cur: index of g_name, -1 if not listed */

static int g_cw, g_ch;    /* size of the picture area */
static U32 *g_view;       /* its pixels, g_cw per row */
static U32 *g_xmap;       /* per column: picture column (zoom >= 100%) */
static size_t g_view_cap; /* pixels allocated for g_view */
static int g_xmap_cap;
static int g_dirty = 1;  /* g_view must be drawn again */
static int g_view_valid; /* g_view holds pixels for g_view_* below */
static int g_view_ox, g_view_oy, g_view_zoom, g_view_w, g_view_h;
static int g_fit = 1, g_zoom = ZOOM_ONE; /* g_fit: the zoom follows the window size */
static int g_ox, g_oy;                   /* where the picture's top left corner is in the area */
static U32 *g_small;                     /* the picture scaled to g_sw x g_sh, for zoom < 100% */
static int g_sw, g_sh, g_small_zoom;
static MipLevel g_mips[MAX_MIPS]; /* half-size pyramid built lazily when zooming below 100% */
static int g_nmips;
static char g_init_arg[300];
static int g_init_pending;
static int g_drag, g_dx, g_dy, g_mk_ok; /* moving the picture with the mouse */
static UiBtn g_btns[8];
static int g_nbtns, g_hover = -1;
static HDC g_tb_dc; /* offscreen buffer for flicker-free toolbar painting */
static HBITMAP g_tb_bm;
static HGDIOBJ g_tb_old;
static int g_tb_w;

/* ------------------------------------------------------------------ files */

static int is_image_name(const char *name)
{
    static const char *const ext[] = {"png", "jpg", "jpeg", "jpe", "jfif",
                                      "bmp", "dib", "gif",  "ppm", "pgm"};
    int n = mlen(name), i, dot = -1;
    for (i = n - 1; i > 0 && dot < 0; i--) {
        if (name[i] == '.') {
            dot = i;
        }
    }

    if (dot < 0) {
        return 0;
    }

    for (i = 0; i < (int)(sizeof ext / sizeof ext[0]); i++) {
        if (!sicmp(name + dot + 1, ext[i])) {
            return 1;
        }
    }
    return 0;
}

static void join_path(char *out, int cap, const char *dir, const char *name)
{
    int n;
    scpy(out, dir, cap);

    n = mlen(out);
    if (n && out[n - 1] != '\\' && out[n - 1] != '/') {
        scat(out, "\\", cap);
    }

    scat(out, name, cap);
}

/* Read and decode a file. NULL, or why it cannot be shown. */
static const char *load_image(const char *path, Image *im)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD size, hi = 0, got = 0, done = 0;
    const char *e = NULL;
    U8 *data;

    memset(im, 0, sizeof *im);

    if (f == INVALID_HANDLE_VALUE) {
        return "the file cannot be opened";
    }

    size = GetFileSize(f, &hi);
    if (hi || size > MAX_FILE_BYTES) {
        e = "the file is larger than 512 MB";
    } else if (!size) {
        e = "the file is empty";
    }

    if (e) {
        CloseHandle(f);
        return e;
    }

    data = (U8 *)img_alloc(size);
    if (!data) {
        CloseHandle(f);
        return "not enough memory for the file";
    }

    while (done < size && ReadFile(f, data + done, size - done, &got, NULL) && got) {
        done += got;
    }
    CloseHandle(f);
    e = done == size ? img_decode(data, size, im) : "the file cannot be read";
    img_release(data);
    return e;
}

/* List the pictures of g_dir in g_names, sorted without regard to case. */
static void scan_dir(void)
{
    WIN32_FIND_DATAA fd;
    char pat[320];
    HANDLE h;
    int used = 0, i, j;

    g_nfiles = 0;
    join_path(pat, sizeof pat, g_dir, "*");

    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        int n = mlen(fd.cFileName);

        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_image_name(fd.cFileName)) {
            continue;
        }

        if (g_nfiles == MAX_FILES || used + n + 1 > NAME_BYTES) {
            break;
        }

        memcpy(g_names + used, fd.cFileName, (size_t)n + 1);
        g_off[g_nfiles++] = (U16)used;
        used += n + 1;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    for (i = 1; i < g_nfiles; i++) { /* insertion sort */
        U16 v = g_off[i];
        for (j = i; j > 0 && sicmp(g_names + g_off[j - 1], g_names + v) > 0; j--) {
            g_off[j] = g_off[j - 1];
        }
        g_off[j] = v;
    }
}

/* ------------------------------------------------------------------- view */

static int shown_w(int zoom)
{
    int v = (int)(((I64)g_img.w * zoom + 32768) >> 16);
    return v < 1 ? 1 : v;
}
static int shown_h(int zoom)
{
    int v = (int)(((I64)g_img.h * zoom + 32768) >> 16);
    return v < 1 ? 1 : v;
}

/* The zoom at which the whole picture is visible, 100% at most. */
static int fit_zoom(void)
{
    I64 zx, zy;

    if (!g_img.px || g_cw <= 0 || g_ch <= 0) {
        return ZOOM_ONE;
    }

    zx = ((I64)g_cw << 16) / g_img.w;

    zy = ((I64)g_ch << 16) / g_img.h;
    if (zy < zx) {
        zx = zy;
    }

    if (zx > ZOOM_ONE) {
        zx = ZOOM_ONE;
    }

    return zx < 656 ? 656 : (int)zx; /* 1% at least */
}

/* Centre the picture where it is smaller than the area; elsewhere keep the area covered. */
static void clamp_view(void)
{
    int dw, dh;

    if (!g_img.px) {
        return;
    }

    if (g_fit) {
        g_zoom = fit_zoom();
    }

    dw = shown_w(g_zoom);
    dh = shown_h(g_zoom);

    if (dw <= g_cw) {
        g_ox = (g_cw - dw) / 2;
    } else if (g_ox > 0) {
        g_ox = 0;
    } else if (g_ox < g_cw - dw) {
        g_ox = g_cw - dw;
    }

    if (dh <= g_ch) {
        g_oy = (g_ch - dh) / 2;
    } else if (g_oy > 0) {
        g_oy = 0;
    } else if (g_oy < g_ch - dh) {
        g_oy = g_ch - dh;
    }
}

static void mip_free(void)
{
    int i;
    for (i = 0; i < g_nmips; i++) {
        img_release(g_mips[i].px);
        g_mips[i].px = NULL;
    }
    g_nmips = 0;
}

static void mip_build(void)
{
    const U32 *src = g_img.px;
    int pw = g_img.w, ph = g_img.h;

    if (g_nmips > 0 || !src) {
        return;
    }

    while (g_nmips < MAX_MIPS && (pw >= 128 || ph >= 128)) {
        int nw = pw > 1 ? pw >> 1 : 1, nh = ph > 1 ? ph >> 1 : 1;
        int x, y;

        U32 *dst = (U32 *)img_alloc((size_t)nw * nh * 4);
        if (!dst) {
            break;
        }

        for (y = 0; y < nh; y++) {
            const U32 *r0 = src + (size_t)(y * 2) * pw;
            const U32 *r1 = (y * 2 + 1 < ph) ? r0 + pw : r0;
            U32 *o = dst + (size_t)y * nw;

            if (!g_img.alpha) {
                for (x = 0; x < nw; x++) {
                    int x0 = x * 2, x1 = (x0 + 1 < pw) ? x0 + 1 : x0;
                    U32 p0 = r0[x0], p1 = r0[x1], p2 = r1[x0], p3 = r1[x1];
                    U32 r = (((p0 >> 16) & 255) + ((p1 >> 16) & 255) + ((p2 >> 16) & 255) +
                             ((p3 >> 16) & 255) + 2) >>
                            2;
                    U32 g = (((p0 >> 8) & 255) + ((p1 >> 8) & 255) + ((p2 >> 8) & 255) +
                             ((p3 >> 8) & 255) + 2) >>
                            2;
                    U32 b = ((p0 & 255) + (p1 & 255) + (p2 & 255) + (p3 & 255) + 2) >> 2;
                    o[x] = IMG_RGB(r, g, b);
                }
            } else {
                for (x = 0; x < nw; x++) {
                    int x0 = x * 2, x1 = (x0 + 1 < pw) ? x0 + 1 : x0;
                    U32 ps[4] = {r0[x0], r0[x1], r1[x0], r1[x1]};
                    U32 sa = 0, sr = 0, sg = 0, sb = 0;
                    int k;
                    for (k = 0; k < 4; k++) {
                        U32 a = ps[k] >> 24;
                        sa += a;
                        sr += ((ps[k] >> 16) & 255) * a;
                        sg += ((ps[k] >> 8) & 255) * a;
                        sb += (ps[k] & 255) * a;
                    }

                    if (!sa) {
                        o[x] = 0;
                    } else {
                        o[x] = ((sa + 2) >> 2) << 24 | ((sr + sa / 2) / sa) << 16 |
                               ((sg + sa / 2) / sa) << 8 | ((sb + sa / 2) / sa);
                    }
                }
            }
        }
        g_mips[g_nmips].px = dst;
        g_mips[g_nmips].w = nw;
        g_mips[g_nmips].h = nh;
        g_nmips++;
        src = dst;
        pw = nw;
        ph = nh;
    }
}

/* Scale the picture down to g_sw x g_sh: every result pixel is the average of
   the picture pixels it stands for, box-filtered from the coarsest pyramid
   level that is at least g_sw x g_sh. With transparency the colours are
   weighted by their alpha. 0 if there is no memory. */
static int build_small(void)
{
    int sw = shown_w(g_zoom), sh = shown_h(g_zoom), w = g_img.w, h = g_img.h, x, y, i, j;
    const U32 *src = g_img.px;
    U32 *acc, *out;
    int *xb;

    if (g_small && g_small_zoom == g_zoom) {
        return 1;
    }

    img_release(g_small);
    g_small = NULL;

    if (sw > w) {
        sw = w;
    }

    if (sh > h) {
        sh = h;
    }

    mip_build();
    for (i = 0; i < g_nmips; i++) {
        if (g_mips[i].w >= sw && g_mips[i].h >= sh) {
            src = g_mips[i].px;
            w = g_mips[i].w;
            h = g_mips[i].h;
        } else {
            break;
        }
    }
    out = (U32 *)img_alloc((size_t)sw * sh * 4);
    acc = (U32 *)img_alloc((size_t)sw * 16);

    xb = (int *)img_alloc(((size_t)sw + 1) * sizeof(int));
    if (!out || !acc || !xb) {
        img_release(out);
        img_release(acc);
        img_release(xb);
        return 0;
    }

    for (i = 0; i <= sw; i++) {
        xb[i] = (int)((I64)i * w / sw);
    }
    for (j = 0; j < sh; j++) {
        int y0 = (int)((I64)j * h / sh), y1 = (int)((I64)(j + 1) * h / sh);
        U32 *o = out + (size_t)j * sw;

        if (y1 <= y0) {
            y1 = y0 + 1;
        }

        memset(acc, 0, (size_t)sw * 16);
        for (y = y0; y < y1; y++) {
            const U32 *s = src + (size_t)y * w;
            for (i = 0; i < sw; i++) {
                U32 *a = acc + i * 4;
                int x1 = xb[i + 1] > xb[i] ? xb[i + 1] : xb[i] + 1;

                if (g_img.alpha) {
                    for (x = xb[i]; x < x1; x++) {
                        U32 p = s[x], al = p >> 24;
                        a[0] += al;
                        a[1] += ((p >> 16) & 255) * al;
                        a[2] += ((p >> 8) & 255) * al;
                        a[3] += (p & 255) * al;
                    }
                } else {
                    for (x = xb[i]; x < x1; x++) {
                        U32 p = s[x];
                        a[1] += (p >> 16) & 255;
                        a[2] += (p >> 8) & 255;
                        a[3] += p & 255;
                    }
                }
            }
        }
        for (i = 0; i < sw; i++) {
            const U32 *a = acc + i * 4;
            U32 n = (U32)(y1 - y0) * (U32)((xb[i + 1] > xb[i] ? xb[i + 1] : xb[i] + 1) - xb[i]),
                half = n / 2;

            if (!g_img.alpha) {
                o[i] = IMG_RGB((a[1] + half) / n, (a[2] + half) / n, (a[3] + half) / n);
            } else if (!a[0]) {
                o[i] = 0;
            } else {
                o[i] = ((a[0] + half) / n) << 24 | ((a[1] + a[0] / 2) / a[0]) << 16 |
                       ((a[2] + a[0] / 2) / a[0]) << 8 | ((a[3] + a[0] / 2) / a[0]);
            }
        }
    }
    img_release(acc);
    img_release(xb);
    g_small = out;
    g_sw = sw;
    g_sh = sh;
    g_small_zoom = g_zoom;
    return 1;
}

/* One picture pixel over the checkerboard square of screen position (dx, dy) in the picture. */
static U32 over_checker(U32 p, int dx, int dy)
{
    U32 a = p >> 24, c = ((dx >> 3) ^ (dy >> 3)) & 1 ? CHECK_B : CHECK_A, na = 255 - a;
    U32 r = (((p >> 16) & 255) * a + ((c >> 16) & 255) * na + 127) / 255;
    U32 g = (((p >> 8) & 255) * a + ((c >> 8) & 255) * na + 127) / 255;
    U32 b = ((p & 255) * a + (c & 255) * na + 127) / 255;
    return IMG_RGB(r, g, b);
}

/* Make sure g_view holds g_cw x g_ch pixels and g_xmap g_cw entries. */
static int view_ensure(void)
{
    size_t need = (size_t)g_cw * g_ch;
    if (need > g_view_cap) {
        img_release(g_view);
        g_view = (U32 *)img_alloc(need * 4);
        g_view_cap = g_view ? need : 0;
    }

    if (g_cw > g_xmap_cap) {
        img_release(g_xmap);
        g_xmap = (U32 *)img_alloc((size_t)g_cw * 4);
        g_xmap_cap = g_xmap ? g_cw : 0;
    }

    return g_view && g_xmap;
}

static void clear_view_rect(int x0, int y0, int x1, int y1)
{
    int x, y;

    if (x0 < 0) {
        x0 = 0;
    }

    if (y0 < 0) {
        y0 = 0;
    }

    if (x1 > g_cw) {
        x1 = g_cw;
    }

    if (y1 > g_ch) {
        y1 = g_ch;
    }

    for (y = y0; y < y1; y++) {
        U32 *o = g_view + (size_t)y * g_cw;
        for (x = x0; x < x1; x++) {
            o[x] = BG_PIXEL;
        }
    }
}

/* Render only the rectangle [rx0, rx1) x [ry0, ry1) of g_view; clears only the margins. */
static void render_rect(int rx0, int ry0, int rx1, int ry1, int dw, int dh, int use_small)
{
    int x, y, ix0, iy0, ix1, iy1;

    if (rx0 < 0) {
        rx0 = 0;
    }

    if (ry0 < 0) {
        ry0 = 0;
    }

    if (rx1 > g_cw) {
        rx1 = g_cw;
    }

    if (ry1 > g_ch) {
        ry1 = g_ch;
    }

    if (rx0 >= rx1 || ry0 >= ry1) {
        return;
    }

    ix0 = g_ox > rx0 ? g_ox : rx0;
    iy0 = g_oy > ry0 ? g_oy : ry0;
    ix1 = g_ox + dw < rx1 ? g_ox + dw : rx1;
    iy1 = g_oy + dh < ry1 ? g_oy + dh : ry1;

    if (ix0 >= ix1 || iy0 >= iy1) {
        clear_view_rect(rx0, ry0, rx1, ry1);
        return;
    }

    if (ry0 < iy0) {
        clear_view_rect(rx0, ry0, rx1, iy0);
    }

    if (iy1 < ry1) {
        clear_view_rect(rx0, iy1, rx1, ry1);
    }

    if (rx0 < ix0) {
        clear_view_rect(rx0, iy0, ix0, iy1);
    }

    if (ix1 < rx1) {
        clear_view_rect(ix1, iy0, rx1, iy1);
    }

    if (!use_small) {
        for (x = ix0; x < ix1; x++) {
            I64 sx = ((I64)(x - g_ox) << 16) / g_zoom;
            g_xmap[x] = (U32)(sx >= g_img.w ? g_img.w - 1 : sx);
        }
    }

    for (y = iy0; y < iy1; y++) {
        U32 *o = g_view + (size_t)y * g_cw;
        const U32 *s;

        if (use_small) {
            s = g_small + (size_t)(y - g_oy) * g_sw - g_ox;

            if (!g_img.alpha) {
                memcpy(o + ix0, s + ix0, (size_t)(ix1 - ix0) * 4);
            } else {
                for (x = ix0; x < ix1; x++) {
                    o[x] = (s[x] >> 24) == 255 ? s[x] : over_checker(s[x], x - g_ox, y - g_oy);
                }
            }
        } else {
            I64 sy = ((I64)(y - g_oy) << 16) / g_zoom;
            s = g_img.px + (size_t)(sy >= g_img.h ? g_img.h - 1 : sy) * g_img.w;

            if (!g_img.alpha) {
                for (x = ix0; x < ix1; x++) {
                    o[x] = s[g_xmap[x]];
                }
            } else {
                for (x = ix0; x < ix1; x++) {
                    U32 p = s[g_xmap[x]];
                    o[x] = (p >> 24) == 255 ? p : over_checker(p, x - g_ox, y - g_oy);
                }
            }
        }
    }
}

/* Draw the picture area into g_view. On pan (same size and zoom), shift the
   existing pixels and render only the newly exposed strips. */
static void render(void)
{
    int dw, dh, use_small;

    g_dirty = 0;

    if (!g_img.px) {
        clear_view_rect(0, 0, g_cw, g_ch);
        g_view_valid = 0;
        return;
    }

    clamp_view();
    dw = shown_w(g_zoom);
    dh = shown_h(g_zoom);

    use_small = g_zoom < ZOOM_ONE && build_small();
    if (use_small) {
        dw = g_sw;
        dh = g_sh;
    }

    if (g_view_valid && g_view_zoom == g_zoom && g_view_w == g_cw && g_view_h == g_ch) {
        int dx = g_ox - g_view_ox, dy = g_oy - g_view_oy;
        if (dx == 0 && dy == 0) {
            return;
        }

        if ((dx < 0 ? -dx : dx) < g_cw && (dy < 0 ? -dy : dy) < g_ch) {
            int cw = g_cw - (dx < 0 ? -dx : dx);
            int ch = g_ch - (dy < 0 ? -dy : dy);
            int sx0 = dx < 0 ? -dx : 0, dx0 = dx > 0 ? dx : 0;
            int y;

            if (dy <= 0) {
                for (y = 0; y < ch; y++) {
                    memmove(g_view + (size_t)y * g_cw + dx0, g_view + (size_t)(y - dy) * g_cw + sx0,
                            (size_t)cw * 4);
                }
            } else {
                for (y = ch - 1; y >= 0; y--) {
                    memmove(g_view + (size_t)(y + dy) * g_cw + dx0, g_view + (size_t)y * g_cw + sx0,
                            (size_t)cw * 4);
                }
            }

            /* Render newly exposed horizontal strip */
            int hy0 = dy > 0 ? 0 : g_ch + dy;
            int hy1 = dy > 0 ? dy : g_ch;

            if (dy != 0) {
                render_rect(0, hy0, g_cw, hy1, dw, dh, use_small);
            }

            /* Render newly exposed vertical strip (excluding horizontal strip) */
            if (dx != 0) {
                int vy0 = dy > 0 ? dy : 0;
                int vy1 = dy > 0 ? g_ch : g_ch + dy;
                int vx0 = dx > 0 ? 0 : g_cw + dx;
                int vx1 = dx > 0 ? dx : g_cw;
                render_rect(vx0, vy0, vx1, vy1, dw, dh, use_small);
            }

            g_view_ox = g_ox;
            g_view_oy = g_oy;
            return;
        }
    }

    render_rect(0, 0, g_cw, g_ch, dw, dh, use_small);
    g_view_valid = 1;
    g_view_ox = g_ox;
    g_view_oy = g_oy;
    g_view_zoom = g_zoom;
    g_view_w = g_cw;
    g_view_h = g_ch;
}

/* Copy the picture area to the window; the text of the empty state goes on top. */
static void present(HDC dc)
{
    BITMAPINFO bmi;

    if (g_cw <= 0 || g_ch <= 0) {
        return;
    }

    if (!g_img.px) {
        char l1[300];
        const char *l2 = g_err;
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bm = mem ? CreateCompatibleBitmap(dc, g_cw, g_ch) : NULL;
        HDC dst = (mem && bm) ? mem : dc;
        HGDIOBJ old_bm = (mem && bm) ? SelectObject(mem, bm) : NULL;
        HGDIOBJ old = SelectObject(dst, g_font);
        int base_y = (mem && bm) ? 0 : TB_H;
        int y = base_y + g_ch / 2 - g_char_h - 3, n;
        fill_r(dst, 0, base_y, g_cw, base_y + g_ch, C_CRUST);

        if (g_err[0]) {
            sfmt(l1, sizeof l1, "Cannot show %s", g_name);
        } else {
            scpy(l1, "No picture is open", sizeof l1);
            l2 = "Open one from Files, or run: images <file>";
        }

        SetBkMode(dst, TRANSPARENT);
        n = mlen(l1);
        SetTextColor(dst, C_TEXT);
        TextOutA(dst, (g_cw - n * g_char_w) / 2, y, l1, n);
        n = mlen(l2);
        SetTextColor(dst, C_OVERLAY1);
        TextOutA(dst, (g_cw - n * g_char_w) / 2, y + g_char_h + 6, l2, n);
        SelectObject(dst, old);

        if (mem && bm) {
            BitBlt(dc, 0, TB_H, g_cw, g_ch, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old_bm);
        }

        if (bm) {
            DeleteObject(bm);
        }

        if (mem) {
            DeleteDC(mem);
        }

        return;
    }

    if (!view_ensure()) {
        fill_r(dc, 0, TB_H, g_cw, TB_H + g_ch, C_CRUST);
        return;
    }

    if (g_dirty) {
        render();
    }

    memset(&bmi, 0, sizeof bmi);
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = g_cw;
    bmi.bmiHeader.biHeight = -g_ch; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, 0, TB_H, (DWORD)g_cw, (DWORD)g_ch, 0, 0, 0, (UINT)g_ch, g_view, &bmi,
                      DIB_RGB_COLORS);
}

static void redraw_view(void)
{
    RECT rc;
    g_dirty = 1;
    rc.left = 0;
    rc.top = TB_H;
    rc.right = g_cw;
    rc.bottom = TB_H + g_ch;
    InvalidateRect(g_hwnd, &rc, FALSE);
}

/* ---------------------------------------------------------------- toolbar */

static int zoom_percent(void) { return (int)(((I64)g_zoom * 100 + 32768) >> 16); }

static void set_title(void)
{
    char t[340];

    if (g_img.px) {
        sfmt(t, sizeof t, "Images - %s (%d%%)", g_name, zoom_percent());
    } else if (g_name[0]) {
        sfmt(t, sizeof t, "Images - %s", g_name);
    } else {
        scpy(t, "Images", sizeof t);
    }

    SetWindowTextA(g_hwnd, t);
}

static void tb_layout(void)
{
    int x = 10, cap = (int)(sizeof g_btns / sizeof g_btns[0]), have = g_img.px != NULL;
    g_nbtns = 0;
    ui_btn_add(g_btns, &g_nbtns, cap, x, BTN_Y, 34, BTN_H, ID_PREV, "<", g_nfiles > 1, 0);
    x += 38;
    ui_btn_add(g_btns, &g_nbtns, cap, x, BTN_Y, 34, BTN_H, ID_NEXT, ">", g_nfiles > 1, 0);
    x += 46;
    ui_btn_add(g_btns, &g_nbtns, cap, x, BTN_Y, 46, BTN_H, ID_FIT, "Fit", have, have && g_fit);
    x += 50;
    ui_btn_add(g_btns, &g_nbtns, cap, x, BTN_Y, 46, BTN_H, ID_ONE, "1:1", have,
               have && !g_fit && g_zoom == ZOOM_ONE);
    x += 58;
    ui_btn_add(g_btns, &g_nbtns, cap, x, BTN_Y, 34, BTN_H, ID_OUT, "-", have, 0);
    x += 38;
    ui_btn_add(g_btns, &g_nbtns, cap, x, BTN_Y, 34, BTN_H, ID_IN, "+", have, 0);
}

static void tb_free_buf(void)
{
    if (g_tb_dc) {
        if (g_tb_old) {
            SelectObject(g_tb_dc, g_tb_old);
        }

        DeleteDC(g_tb_dc);
        g_tb_dc = NULL;
        g_tb_old = NULL;
    }

    if (g_tb_bm) {
        DeleteObject(g_tb_bm);
        g_tb_bm = NULL;
    }

    g_tb_w = 0;
}

static HDC tb_ensure_buf(HDC dst)
{
    if (g_cw <= 0) {
        return NULL;
    }

    if (g_tb_dc && g_tb_bm && g_tb_w == g_cw) {
        return g_tb_dc;
    }

    tb_free_buf();

    g_tb_dc = CreateCompatibleDC(dst);
    if (!g_tb_dc) {
        return NULL;
    }

    g_tb_bm = CreateCompatibleBitmap(dst, g_cw, TB_H);
    if (!g_tb_bm) {
        tb_free_buf();
        return NULL;
    }

    g_tb_old = SelectObject(g_tb_dc, g_tb_bm);
    g_tb_w = g_cw;
    return g_tb_dc;
}

static void tb_draw(HDC dst)
{
    char info[200], name[264];
    int i, x, ty = (TB_H - 1 - g_char_h) / 2, room, n;
    HDC mem = tb_ensure_buf(dst);
    HDC dc = mem ? mem : dst;
    HGDIOBJ old = SelectObject(dc, g_font);

    tb_layout();
    fill_r(dc, 0, 0, g_cw, TB_H - 1, C_MANTLE);
    fill_r(dc, 0, TB_H - 1, g_cw, TB_H, C_SURFACE0);
    SetBkMode(dc, TRANSPARENT);
    for (i = 0; i < g_nbtns; i++) {
        const UiBtn *b = &g_btns[i];
        int hov = i == g_hover && b->enabled, lw = mlen(b->label) * g_char_w;

        if (b->active) {
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, C_BLUE);
        } else {
            round_r(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                    hov ? C_SURFACE1 : C_SURFACE0, hov ? C_SURFACE2 : C_SURFACE1);
        }

        SetTextColor(dc, !b->enabled ? C_OVERLAY0 : b->active ? C_CRUST : C_TEXT);
        TextOutA(dc, b->r.left + (b->r.right - b->r.left - lw) / 2,
                 b->r.top + (BTN_H - g_char_h) / 2, b->label, mlen(b->label));
    }

    /* right of the buttons: the name, then size, format, zoom and the place in the folder */
    x = g_btns[g_nbtns - 1].r.right + 18;
    info[0] = 0;

    if (g_img.px) {
        sfmt(info, sizeof info, "%d x %d  %s  %d%%", g_img.w, g_img.h, g_img.fmt, zoom_percent());

        if (g_cur >= 0 && g_nfiles > 1) {
            char pos[40];
            sfmt(pos, sizeof pos, "  %d of %d", g_cur + 1, g_nfiles);
            scat(info, pos, sizeof info);
        }
    }

    room = (g_cw - 12 - x) / g_char_w - mlen(info) - 2; /* characters left for the name */
    scpy(name, g_name, sizeof name);
    n = mlen(name);

    if (room < 4) {
        n = 0;
    } else if (n > room) {
        name[room - 2] = '.';
        name[room - 1] = '.';
        n = room;
    }

    if (n) {
        SetTextColor(dc, g_err[0] ? C_RED : C_TEXT);
        TextOutA(dc, x, ty, name, n);
        x += (n + 2) * g_char_w;
    }

    if (info[0] && x + mlen(info) * g_char_w <= g_cw - 8) {
        SetTextColor(dc, C_SUBTEXT);
        TextOutA(dc, x, ty, info, mlen(info));
    }

    SelectObject(dc, old);

    if (mem) {
        BitBlt(dst, 0, 0, g_cw, TB_H, mem, 0, 0, SRCCOPY);
    }
}

static void tb_invalidate(void)
{
    RECT rc;
    rc.left = 0;
    rc.top = 0;
    rc.right = g_cw;
    rc.bottom = TB_H;
    InvalidateRect(g_hwnd, &rc, FALSE);
}

/* The view changed: new title, toolbar and picture area. */
static void view_changed(void)
{
    clamp_view();
    g_dirty = 1;
    set_title();
    InvalidateRect(g_hwnd, NULL, FALSE);
}

/* ------------------------------------------------------------- operations */

/* Show the file `name` of g_dir. On failure the window says why (g_err). */
static void open_name(const char *name)
{
    char path[600];
    const char *e;
    int i;

    img_free(&g_img);
    img_release(g_small);
    g_small = NULL;
    mip_free();
    g_view_valid = 0;
    scpy(g_name, name, sizeof g_name);
    join_path(path, sizeof path, g_dir, g_name);
    e = load_image(path, &g_img);
    scpy(g_err, e ? e : "", sizeof g_err);
    g_cur = -1;
    for (i = 0; i < g_nfiles && g_cur < 0; i++) {
        if (!sicmp(g_names + g_off[i], g_name)) {
            g_cur = i;
        }
    }
    g_fit = 1;
    g_zoom = ZOOM_ONE;
    g_ox = g_oy = 0;
    view_changed();
}

/* Open a file given by any path: its folder becomes the folder of Previous/Next. */
static void open_path(const char *arg)
{
    char full[300];
    int n, i;

    if (!GetFullPathNameA(arg, sizeof full, full, NULL)) {
        scpy(full, arg, sizeof full);
    }

    n = mlen(full);
    for (i = n; i > 0 && full[i - 1] != '\\' && full[i - 1] != '/'; i--) {
    }
    scpy(g_dir, full,
         i + 1 < (int)sizeof g_dir ? i + 1 : (int)sizeof g_dir); /* keeps the "\" of "C:\" */

    if (i > 3) {
        g_dir[i - 1] = 0;
    }

    scan_dir();
    open_name(full + i);
}

static void step_file(int to)
{
    if (g_nfiles < 1) {
        return;
    }

    if (to < 0) {
        to = g_nfiles - 1;
    }

    if (to >= g_nfiles) {
        to = 0;
    }

    if (to != g_cur) {
        open_name(g_names + g_off[to]);
    }
}

/* Change the zoom; the picture point at (ax, ay) of the area stays where it is. */
static void set_zoom(int zoom, int ax, int ay)
{
    I64 px, py;

    if (!g_img.px) {
        return;
    }

    clamp_view();
    px = ((I64)(ax - g_ox) << 24) / g_zoom; /* picture position under the anchor, 24.8 */
    py = ((I64)(ay - g_oy) << 24) / g_zoom;
    g_fit = 0;
    g_zoom = zoom;
    g_ox = ax - (int)((px * zoom) >> 24);
    g_oy = ay - (int)((py * zoom) >> 24);
    view_changed();
}

static void zoom_step(int dir, int ax, int ay)
{
    static const int pct[] = {2,   3,   5,   7,   10,  15,  20,  25,   33,   50,   67,  75,
                              100, 150, 200, 300, 400, 600, 800, 1200, 1600, 2400, 3200};
    int n = (int)(sizeof pct / sizeof pct[0]), i, cur, z = 0;

    if (!g_img.px) {
        return;
    }

    clamp_view();
    cur = g_zoom;

    if (dir > 0) {
        for (i = 0; i < n && !z; i++) {
            if (pct[i] * ZOOM_ONE / 100 > cur + cur / 200) {
                z = (int)((I64)pct[i] * ZOOM_ONE / 100);
            }
        }
    } else {
        for (i = n - 1; i >= 0 && !z; i--) {
            if ((I64)pct[i] * ZOOM_ONE / 100 < cur - cur / 200) {
                z = (int)((I64)pct[i] * ZOOM_ONE / 100);
            }
        }
    }

    if (z) {
        set_zoom(z, ax, ay);
    }
}

static void command(int id)
{
    switch (id) {
    case ID_PREV: step_file(g_cur < 0 ? 0 : g_cur - 1); break;
    case ID_NEXT: step_file(g_cur + 1); break;
    case ID_FIT:
        if (g_img.px) {
            g_fit = 1;
            view_changed();
        }

        break;
    case ID_ONE: set_zoom(ZOOM_ONE, g_cw / 2, g_ch / 2); break;
    case ID_OUT: zoom_step(-1, g_cw / 2, g_ch / 2); break;
    case ID_IN: zoom_step(1, g_cw / 2, g_ch / 2); break;
    }
}

static void pan(int dx, int dy)
{
    if (!g_img.px) {
        return;
    }

    g_ox += dx;
    g_oy += dy;
    clamp_view();
    redraw_view();
}

/* ----------------------------------------------------------------- window */

static void sync_size(void)
{
    RECT rc;

    if (!GetClientRect(g_hwnd, &rc)) {
        return;
    }

    g_cw = rc.right - rc.left;
    g_ch = rc.bottom - rc.top - TB_H;

    if (g_cw < 0) {
        g_cw = 0;
    }

    if (g_ch < 0) {
        g_ch = 0;
    }

    clamp_view();
    g_dirty = 1;
}

static void set_hover(int i)
{
    if (i >= 0 && (i >= g_nbtns || !g_btns[i].enabled || g_btns[i].active)) {
        i = -1;
    }

    if (i != g_hover) {
        g_hover = i;
        tb_invalidate();
    }
}

static void drag_end(void)
{
    if (g_drag) {
        g_drag = 0;
        ReleaseCapture();
    }
}

static int g_tracking_leave = 0;

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    int x = (short)LOWORD(lp), y = (short)HIWORD(lp);

    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);

        if (ps.rcPaint.top < TB_H) {
            tb_draw(dc);
        }

        if (ps.rcPaint.bottom > TB_H) {
            present(dc);
        }

        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            int old = g_zoom;
            sync_size();

            if (g_zoom != old) {
                set_title();
            }
        }

        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        drag_end();
        g_mk_ok |= (int)(wp & MK_LBUTTON);

        if (y < TB_H) {
            int i = ui_btn_hit(g_btns, g_nbtns, x, y);
            if (i >= 0 && g_btns[i].enabled) {
                command(g_btns[i].id);
            }
        } else if (g_img.px && (shown_w(g_zoom) > g_cw || shown_h(g_zoom) > g_ch)) {
            g_drag = 1;
            g_dx = x - g_ox;
            g_dy = y - g_oy;
            SetCapture(hwnd);
        }

        return 0;
    case WM_MOUSEMOVE:
        ui_track_mouse_leave(hwnd, &g_tracking_leave);

        /* The move also ends without its button, in case the button-up message
           was lost; trusted only once a button-down has shown the flag set. */
        if (g_drag && (g_mk_ok & MK_LBUTTON) && !(wp & MK_LBUTTON)) {
            drag_end();
        }

        if (g_drag) {
            g_ox = x - g_dx;
            g_oy = y - g_dy;
            clamp_view();
            redraw_view();
        } else {
            set_hover(y < TB_H ? ui_btn_hit(g_btns, g_nbtns, x, y) : -1);
        }

        return 0;
    case WM_LBUTTONUP: drag_end(); return 0;
    case WM_MOUSELEAVE:
        g_tracking_leave = 0;

        if (!g_drag) {
            set_hover(-1);
        }

        return 0;
    case WM_MOUSEWHEEL: {
        POINT pt;
        pt.x = x;
        pt.y = y;
        ScreenToClient(hwnd, &pt);
        pt.y -= TB_H;

        if (pt.x < 0 || pt.x >= g_cw || pt.y < 0 || pt.y >= g_ch) {
            pt.x = g_cw / 2;
            pt.y = g_ch / 2;
        }

        zoom_step((short)HIWORD(wp) > 0 ? 1 : -1, pt.x, pt.y);
        return 0;
    }
    case WM_KEYDOWN:
        switch (wp) {
        case VK_LEFT:
        case VK_PRIOR:
        case VK_BACK: command(ID_PREV); break;
        case VK_RIGHT:
        case VK_NEXT:
        case VK_SPACE: command(ID_NEXT); break;
        case VK_HOME: step_file(0); break;
        case VK_END: step_file(g_nfiles - 1); break;
        case VK_UP: pan(0, 80); break;
        case VK_DOWN: pan(0, -80); break;
        case VK_ESCAPE: DestroyWindow(hwnd); break;
        }
        return 0;
    case WM_CHAR:
        if (wp == '+' || wp == '=') {
            command(ID_IN);
        } else if (wp == '-' || wp == '_') {
            command(ID_OUT);
        } else if (wp == '0' || wp == 'f' || wp == 'F') {
            command(ID_FIT);
        } else if (wp == '1') {
            command(ID_ONE);
        }

        return 0;
    case WM_OPEN_INIT:
        if (g_init_pending) {
            g_init_pending = 0;

            if (g_init_arg[0]) {
                open_path(g_init_arg);
            } else {
                scpy(g_dir, "C:\\screenshots", sizeof g_dir);
                scan_dir();

                if (g_nfiles) {
                    open_name(g_names + g_off[g_nfiles - 1]);
                } else {
                    g_dir[0] = 0;
                }
            }
        }

        return 0;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        tb_free_buf();
        mip_free();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------ start */

/* images --info: one line per file on the standard output. Returns the exit code. */
static int info_mode(const char *args)
{
    char path[300];
    int rc = 0, files = 0;
    while (next_arg(&args, path, sizeof path)) {
        Image im;
        const char *e = load_image(path, &im);
        files++;

        if (e) {
            outf("images: %s: error: %s\r\n", path, e);
            rc = 1;
        } else {
            U32 hash = 2166136261u; /* FNV-1a over the pixel bytes: B, G, R, A */
            size_t k, np = (size_t)im.w * im.h;
            for (k = 0; k < np; k++) {
                U32 p = im.px[k];
                hash = (hash ^ (p & 255)) * 16777619u;
                hash = (hash ^ ((p >> 8) & 255)) * 16777619u;
                hash = (hash ^ ((p >> 16) & 255)) * 16777619u;
                hash = (hash ^ (p >> 24)) * 16777619u;
            }
            outf("images: %s: %s %dx%d, %d bits%s, pixels %08X\r\n", path, im.fmt, im.w, im.h,
                 im.bits, im.alpha ? ", transparency" : "", hash);
            img_free(&im);
        }
    }

    if (!files) {
        out("usage: images --info <file>...\r\n");
        return 1;
    }

    return rc;
}

void entry(void)
{
    static const char cls[] = "PetraImages";
    HINSTANCE inst = GetModuleHandleA(NULL);
    DWORD style = WS_OVERLAPPEDWINDOW;
    const char *args = GetCommandLineA();
    char arg[300];
    WNDCLASSA wc;
    RECT rc;
    MSG msg;

    next_arg(&args, arg, sizeof arg); /* the program name */

    if (!next_arg(&args, arg, sizeof arg)) {
        arg[0] = 0;
    }

    if (!sicmp(arg, "--info")) {
        ExitProcess((UINT)info_mode(args));
    }

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(C_CRUST);
    wc.lpszClassName = cls;

    if (!RegisterClassA(&wc)) {
        ExitProcess(1);
    }

    rc.left = 0;
    rc.top = 0;
    rc.right = CLIENT_W;
    rc.bottom = CLIENT_H;
    AdjustWindowRect(&rc, style, FALSE);

    g_hwnd = CreateWindowExA(0, cls, "Images", style, CW_USEDEFAULT, CW_USEDEFAULT,
                             rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, inst, NULL);
    if (!g_hwnd) {
        ExitProcess(1);
    }

    g_font = CreateFontA(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, FIXED_PITCH, "Consolas");
    ui_measure_font(g_hwnd, g_font, &g_char_w, &g_char_h);
    sync_size();

    scpy(g_init_arg, arg, sizeof g_init_arg);
    g_init_pending = 1;
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    PostMessageA(g_hwnd, WM_OPEN_INIT, 0, 0);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    ExitProcess(0);
}

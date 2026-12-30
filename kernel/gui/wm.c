/* wm.c -- the compositing window manager.
 *
 * Every window owns a surface holding its whole image, decorations
 * included. Clients draw into their surface whenever they like and report
 * what changed (wm_damage); nothing reaches the screen until the window
 * manager thread composes a frame, at most once every FRAME_US:
 *
 *   damage  ->  a short list of dirty screen rectangles
 *   compose ->  each dirty rectangle is rebuilt in a RAM back buffer by
 *               paint(), which walks the window stack from the top and
 *               never draws what an opaque window above will cover
 *   present ->  the dirty rectangles are copied to the (write-combining)
 *               framebuffer, with the mouse cursor laid over the rows it
 *               touches, so the cursor never flickers and video memory is
 *               never read
 *
 * A dirty rectangle is handled in bands of at most BAND_PX pixels. A band
 * that lies inside the opaque part of one window is copied from that
 * window's surface to the framebuffer directly (the back buffer keeps its
 * old pixels there and the band is recorded in s_stale); any other band is
 * composed into the back buffer and then presented from it with the big
 * kernel lock released, so system calls of other CPUs run during the copy
 * to video memory. Only the window manager thread writes the framebuffer.
 *
 * Moving the mouse alone composes nothing: it presents two small
 * rectangles straight from the back buffer, immediately.
 */
#include "pe.h"
#include "gui.h"
#include "amdgpu.h"
#include "gpudev.h"
#include "dev.h"
#include "petra_dev_abi.h"

#define MAX_DIRTY   16
#define MAX_STALE   16
#define GPU_MAX_OPS GPU_COMP_MAX_OPS
#define FRAME_US    16667 /* frame period: 60 frames per second */
#define TICK_US     (1000000 / HZ)
#define BAND_PX \
    (1 << 17) /* pixels per band: 512 KB of the back buffer, still cached when presented */
#define RADIUS             11 /* corner radius of decorated windows and menus */
#define SHADOW             26 /* how far the drop shadow reaches */
#define SHADOW_DY          7  /* it is cast slightly downwards */
#define SHADOW_ALPHA_HI    138
#define SHADOW_ALPHA_LO    84
#define SH_K               (RADIUS + SHADOW + 1)
#define GRAB               5 /* resize handle thickness, inside and outside the border */
#define CORNER_GRAB        14
#define BUTTON_W           32 /* a title bar button; it is as high as the title bar */
#define CUR                24 /* cursor image size */
#define EVQ                256
#define MAX_SCR_W          4096
#define WM_DISP_HZ_CONFIRM 0x80000000u

enum {
    Z_NONE,
    Z_CLIENT,
    Z_TITLE,
    Z_CLOSE,
    Z_MAX,
    Z_MIN,
    Z_RESIZE = 16
}; /* | edges: 1 L, 2 R, 4 T, 8 B */
enum { DRAG_NONE, DRAG_MOVE, DRAG_RESIZE };
enum { CUR_ARROW, CUR_EW, CUR_NS, CUR_NWSE, CUR_NESW, CUR_COUNT };

int g_gui;
volatile u64 g_wm_heartbeat;
i32 g_scr_w, g_scr_h;

static Window s_win[MAX_WIN];
static struct {
    i32 cap_w, cap_h;
} s_cap[MAX_WIN];
static Window *s_z[MAX_WIN]; /* every window, bottom to top */
static int s_nz;
static Window *s_focus;

/* The cursor as presented: shape and screen rectangle (empty = hidden). */
typedef struct Cur {
    Rect r;
    int shape;
} Cur;

static Surface s_fb, s_back;
static i32 s_fb_ox, s_fb_oy;         /* centered offset inside s_fb for CPU lower-res modes */
static int s_disp_cfg_loaded;        /* 1 once C:\PetraOS\config\display.cfg checked */
static u64 s_last_local_input_us;    /* last non-injected mouse button / key press */
static u64 s_last_injected_input_us; /* last Dev Mode injected input event */
static int s_disp_confirm_pending;   /* 1 while a ring-3 refresh switch awaits WM_DISP_HZ_CONFIRM */
static u64 s_disp_confirm_deadline;  /* g_ticks deadline for automatic revert */
static Process *s_disp_confirm_owner; /* process that triggered the pending refresh switch */
static u64 s_disp_switch_us;          /* time_us() when the pending refresh switch completed */
static u32 s_disp_prev_w, s_disp_prev_h, s_disp_prev_hz;
static Thread *s_wm_thread;
typedef struct WmModeReq {
    u32 seq;      /* monotonic sequence number of latest posted request */
    u32 done_seq; /* sequence number most recently completed by wm_main */
    u32 w, h, hz;
    int from_user;
    Process *owner;
    int result;
} WmModeReq;
static KMutex s_mode_req_mtx;
static WmModeReq s_mode_req;
static int s_mode_req_done_chan;
static Rect s_dirty[MAX_DIRTY];
static int s_ndirty;
static Rect s_stale[MAX_STALE]; /* parts of s_back older than the screen (presented from a window
                                   surface) */
static int s_nstale;
static int s_need_frame;
static u64 s_next_frame; /* time_us() at which the next frame is due */
static int s_chan;       /* what the WM thread sleeps on */

static InputEvent s_evq[EVQ];
static u32 s_evh, s_evt;

static i32 s_mx, s_my;
static u32 s_btn;
static u32 s_btn_injected; /* bitmask of held buttons whose press was injected */
/* What GetAsyncKeyState and GetCursorPos read in ring 3 (pe.h). */
static __declspec(align(4096)) union {
    UserInputPage p;
    u8 pad[PAGE_SIZE];
} s_input;
static int s_shape;
static int s_cur_hidden;
static int s_has_clip;
static Rect s_clip;
static Cur s_cur_drawn; /* where the cursor is on the screen right now */
static Window *s_capture, *s_app_capture, *s_hover;
static int s_drag, s_drag_edges;
static Window *s_drag_win;
static i32 s_drag_mx, s_drag_my;
static i64 s_raw_dx, s_raw_dy, s_raw_dz;
static Rect s_drag_start;
static Window *s_press_win; /* title bar button held down */
static int s_press_zone;
static Window *s_btn_hover_win; /* title bar button cluster hovered */
static int s_btn_hover_zone;
static Window *s_click_win; /* for double clicks on a title bar */
static u64 s_click_tick;
static int s_win_alone; /* the Windows key went down and nothing else since */
static u8 s_win_alone_injected;

static u8 s_shadow_hi[SH_K * SH_K];        /* shadow alpha for focused / popup windows */
static u8 s_shadow_lo[SH_K * SH_K];        /* softer shadow alpha for background windows */
static u8 s_corner[RADIUS * RADIUS];       /* coverage of a rounded corner */
static u8 s_ring[RADIUS * RADIUS];         /* coverage of the 1-pixel border along it */
static u32 s_cursor[CUR_COUNT][CUR * CUR]; /* 0xAARRGGBB, alpha 0 = transparent */
static const i8 k_hot[CUR_COUNT][2] = {{1, 1}, {9, 5}, {5, 9}, {7, 7}, {7, 7}};
static u32 s_line[MAX_SCR_W];

static u64 s_frames, s_us_total, s_us_max, s_us_last, s_direct_rows;
static u64 s_perf_frames, s_perf_us, s_perf_max; /* the same for the command "perf" */

static int s_gpu_mode;     /* 1 = DCN3 VSync + MEC0 GPU compositor active */
static int s_gpu_tried;    /* 1 = automatic GPU init attempted */
static int s_gpu_user_off; /* 1 = disabled by 'wm gpu off' */
static int s_gpu_req;      /* +1 = enable, -1 = disable (processed on wm_main) */
static Rect s_gpu_prev_dirty[MAX_DIRTY];
static int s_gpu_nprev;
static Cur s_cur_prev_drawn;
static int s_gpu_present_chan; /* wakes FIFO Vulkan present waiters after flip */
static GpuCompOp s_gpu_ops[GPU_MAX_OPS];
static int s_gpu_nops;
static int s_gpu_ops_overflow;
static int s_gpu_recheck; /* 1 = re-poll pending GFX fences / deferred frees on next tick */
static Window *s_wm_uploading_win; /* non-NULL while win_ensure_gpu_mirror sleeps inside SDMA0 */

static void wm_gpu_defer_vram_free(u64 mc, u64 bytes);
static void wm_gpu_defer_surf_free(Surface s);

static void win_mark_surf_dirty(Window *w, i32 y0, i32 y1)
{
    if (!w || !w->used) {
        return;
    }

    if (y0 < 0) {
        y0 = 0;
    }

    if (y1 > w->surf.h) {
        y1 = w->surf.h;
    }

    if (y0 >= y1) {
        return;
    }

    if (w->gpu_dirty_y0 >= w->gpu_dirty_y1) {
        w->gpu_dirty_y0 = y0;
        w->gpu_dirty_y1 = y1;
    } else {
        if (y0 < w->gpu_dirty_y0) {
            w->gpu_dirty_y0 = y0;
        }

        if (y1 > w->gpu_dirty_y1) {
            w->gpu_dirty_y1 = y1;
        }
    }
}

static void win_gpu_mirror_free(Window *w)
{
    if (w && w->gpu_mirror_mc) {
        u64 mc = w->gpu_mirror_mc;
        u64 bytes = w->gpu_mirror_bytes;
        w->gpu_mirror_mc = 0;
        w->gpu_mirror_bytes = 0;
        w->gpu_dirty_y0 = 0;
        w->gpu_dirty_y1 = 0;
        gpudev_display()->bump_geom_gen();
        wm_gpu_defer_vram_free(mc, bytes);
    }
}

/* ------------------------------------------------------------ geometry */

static int shown(const Window *w) { return w->visible && !w->minimized; }
static int shaped(const Window *w)
{
    return !(w->flags & WF_ALPHA) && (w->flags & (WF_DECOR | WF_POPUP | WF_CUSTOM_FRAME)) &&
           !w->maximized;
}

/* Everything a window can touch on screen: itself and its shadow. */
static Rect extent(const Window *w)
{
    if (!shaped(w)) {
        return w->r;
    }

    return rect_or(w->r, rect_grow(rect_move(w->r, 0, SHADOW_DY), SHADOW));
}

/* The part that hides everything below it. */
static Rect opaque_core(const Window *w)
{
    if ((w->flags & (WF_GLASS | WF_ALPHA)) || w->alpha < 255 || w->has_colorkey ||
        (w->gpu_surf.active && w->gpu_surf.cur.premul_alpha)) {
        return rect(0, 0, 0, 0);
    }

    return shaped(w) ? rect(w->r.x0, w->r.y0 + RADIUS, w->r.x1, w->r.y1 - RADIUS) : w->r;
}

static Rect client_local(const Window *w)
{
    i32 W = w->r.x1 - w->r.x0, H = w->r.y1 - w->r.y0;

    if (!(w->flags & WF_DECOR)) {
        return rect(0, 0, W, H);
    }

    return rect(WM_BORDER, WM_TITLE_H, W - WM_BORDER, H - WM_BORDER);
}

Rect wm_client_rect(const Window *w) { return rect_move(client_local(w), w->r.x0, w->r.y0); }

Surface wm_client(Window *w) { return gfx_sub(&w->surf, client_local(w)); }

static i64 area(Rect r) { return rect_empty(r) ? 0 : (i64)(r.x1 - r.x0) * (r.y1 - r.y0); }

void wm_request_frame(void)
{
    if (!s_need_frame) {
        s_need_frame = 1;
        sched_wake(&s_chan);
    }
}

static void add_dirty(Rect r)
{
    r = rect_and(r, rect(0, 0, g_scr_w, g_scr_h));
    if (rect_empty(r)) {
        return;
    }

    /* Merge with any rectangle it overlaps or nearly touches: a merged box
       that is not much larger than the two is cheaper than two passes. */
    for (int i = 0; i < s_ndirty; i++) {
        Rect u = rect_or(s_dirty[i], r);
        if (area(u) * 4 <= (area(s_dirty[i]) + area(r)) * 5) {
            s_dirty[i] = s_dirty[--s_ndirty];
            r = u;
            i = -1;
        }
    }

    if (s_ndirty == MAX_DIRTY) {
        r = rect_or(r, s_dirty[0]);
        s_dirty[0] = s_dirty[--s_ndirty];
    }

    s_dirty[s_ndirty++] = r;
    wm_request_frame();
}

void wm_damage(Window *w, Rect r)
{
    if (!w->used) {
        return;
    }

    Rect cl = client_local(w);
    win_mark_surf_dirty(w, r.y0 + cl.y0, r.y1 + cl.y0);

    if (!shown(w)) {
        return;
    }

    Rect c = wm_client_rect(w);
    add_dirty(rect_and(rect_move(r, c.x0, c.y0), c));
}

void wm_damage_all(Window *w)
{
    if (!w->used) {
        return;
    }

    win_mark_surf_dirty(w, 0, w->surf.h);

    if (shown(w)) {
        add_dirty(w->r);
    }
}

/* ---------------------------------------------------------- decorations */

static i32 button_x(const Window *w, int zone) /* centre, in window coordinates */
{
    i32 W = w->r.x1 - w->r.x0;
    int idx = zone == Z_CLOSE ? 0 : zone == Z_MAX ? 1 : (w->flags & WF_RESIZE) ? 2 : 1;
    return W - BUTTON_W / 2 - idx * BUTTON_W;
}

static u32 window_border_color(const Window *w)
{
    if (!(w->flags & (WF_DECOR | WF_CUSTOM_FRAME))) {
        return (w->flags & WF_POPUP) ? 0x4A4E6A : C_SURFACE1;
    }

    if (w->flags & WF_DECOR) {
        return C_MANTLE; /* the colour of the title bar: no visible border */
    }

    return w == s_focus ? 0x5A6080 : 0x2D2E42;
}

/* The 10x10 icon of a title bar button around (cx, cy). */
static void draw_button_icon(Surface *s, int zone, int maximized, i32 cx, i32 cy, u32 color, u32 bg)
{
    if (zone == Z_CLOSE) {
        u32 soft = gfx_mix(color, bg, 80); /* the pixels beside the diagonals */
        for (i32 i = 0; i < 9; i++) {
            gfx_fill(s, NULL, rect_wh(cx - 5 + i, cy - 4 + i, 1, 1), soft);
            gfx_fill(s, NULL, rect_wh(cx - 4 + i, cy - 5 + i, 1, 1), soft);
            gfx_fill(s, NULL, rect_wh(cx - 5 + i, cy + 3 - i, 1, 1), soft);
            gfx_fill(s, NULL, rect_wh(cx - 4 + i, cy + 4 - i, 1, 1), soft);
        }
        for (i32 i = 0; i < 10; i++) {
            gfx_fill(s, NULL, rect_wh(cx - 5 + i, cy - 5 + i, 1, 1), color);
            gfx_fill(s, NULL, rect_wh(cx - 5 + i, cy + 4 - i, 1, 1), color);
        }
    } else if (zone == Z_MIN) {
        gfx_fill(s, NULL, rect(cx - 5, cy, cx + 5, cy + 1), color);
    } else if (maximized) { /* restore: two squares, one behind the other */
        gfx_frame(s, NULL, rect(cx - 3, cy - 5, cx + 5, cy + 3), color);
        gfx_fill(s, NULL, rect(cx - 5, cy - 3, cx + 3, cy + 5), bg);
        gfx_frame(s, NULL, rect(cx - 5, cy - 3, cx + 3, cy + 5), color);
    } else {
        gfx_frame(s, NULL, rect(cx - 5, cy - 5, cx + 5, cy + 5), color);
    }
}

static void draw_decor(Window *w)
{
    if (!(w->flags & WF_DECOR)) {
        return;
    }

    i32 W = w->r.x1 - w->r.x0, H = w->r.y1 - w->r.y0;
    int focus = w == s_focus;
    Surface *s = &w->surf;
    gfx_fill(s, NULL, rect(0, 0, W, WM_TITLE_H), C_MANTLE);
    gfx_frame(s, NULL, rect(0, 0, W, H), window_border_color(w));

    static const int zones[3] = {Z_CLOSE, Z_MAX, Z_MIN};
    i32 left = W;
    for (int i = 0; i < 3; i++) {
        if (zones[i] == Z_MAX && !(w->flags & WF_RESIZE)) {
            continue;
        }

        i32 cx = button_x(w, zones[i]);
        int is_hov = (w == s_btn_hover_win && zones[i] == s_btn_hover_zone);
        int is_prs = (w == s_press_win && zones[i] == s_press_zone);
        u32 bg = C_MANTLE, icon = focus ? C_SUBTEXT : C_OVERLAY0;

        if (is_hov || is_prs) {
            int cl = zones[i] == Z_CLOSE;
            bg = cl ? C_RED : is_prs ? C_SURFACE1 : C_SURFACE0;

            if (cl && is_prs) {
                bg = gfx_mix(C_CRUST, C_RED, 72);
            }

            icon = cl ? C_CRUST : C_TEXT;
            gfx_fill(s, NULL, rect(cx - BUTTON_W / 2, 0, cx + BUTTON_W / 2, WM_TITLE_H), bg);
        }

        draw_button_icon(s, zones[i], w->maximized, cx, WM_TITLE_H / 2, icon, bg);
        left = cx - BUTTON_W / 2 - 4;
    }
    /* Title: centred in the bar in proportional Inter, pushed left if it would run into buttons. */
    const Font *f = focus ? &font_ui_bold : &font_ui;
    i32 n = gfx_text_fit(f, w->title, -1, left - 14);
    i32 tw = gfx_text_w(f, w->title, n);

    i32 tx = (W - tw) / 2;
    if (tx + tw > left) {
        tx = left - tw;
    }

    if (tx < 12) {
        tx = 12;
    }

    gfx_text(s, NULL, tx, (WM_TITLE_H - f->height) / 2, f, w->title, n, focus ? C_TEXT : C_OVERLAY0,
             -1);
}

static void redecorate(Window *w)
{
    if (!w || !w->used || !(w->flags & WF_DECOR)) {
        return;
    }

    draw_decor(w);
    win_mark_surf_dirty(w, 0, w->surf.h);

    if (shown(w)) {
        add_dirty(w->r); /* the border colour runs all the way round */
    }
}

/* -------------------------------------------------------------- compose */

static u32 darken(u32 p, u32 a)
{
    u32 i = 256 - a;
    return ((((p & 0xFF00FF) * i) >> 8) & 0xFF00FF) | ((((p & 0x00FF00) * i) >> 8) & 0x00FF00);
}

/* Blend n pixels of src over dst with constant alpha a (0..255) using SSE2,
   matching gfx_mix(src[x], dst[x], a) exactly. */
static void blend_row_sse2(u32 *dst, const u32 *src, i32 n, u32 a)
{
    u32 s = a + (a >> 7), inv = 256 - s;
    __m128i zero = _mm_setzero_si128();
    __m128i vs = _mm_set1_epi16((short)s);
    __m128i vi = _mm_set1_epi16((short)inv);
    i32 x = 0;
    for (; x + 4 <= n; x += 4) {
        __m128i sv = _mm_loadu_si128((const __m128i *)(src + x));
        __m128i dv = _mm_loadu_si128((const __m128i *)(dst + x));
        __m128i sl = _mm_unpacklo_epi8(sv, zero);
        __m128i dl = _mm_unpacklo_epi8(dv, zero);
        __m128i sh = _mm_unpackhi_epi8(sv, zero);
        __m128i dh = _mm_unpackhi_epi8(dv, zero);
        __m128i rl =
            _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(sl, vs), _mm_mullo_epi16(dl, vi)), 8);
        __m128i rh =
            _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(sh, vs), _mm_mullo_epi16(dh, vi)), 8);
        _mm_storeu_si128((__m128i *)(dst + x), _mm_packus_epi16(rl, rh));
    }
    for (; x < n; x++) {
        dst[x] = gfx_mix(src[x], dst[x], a);
    }
}

/* Darken n pixels of dst by constant shadow alpha a (0..255) using SSE2,
   matching darken(dst[x], a) exactly. */
static void darken_row_sse2(u32 *dst, i32 n, u32 a)
{
    u32 inv = 256 - a;
    __m128i zero = _mm_setzero_si128();
    __m128i vi = _mm_set1_epi16((short)inv);
    i32 x = 0;
    for (; x + 4 <= n; x += 4) {
        __m128i dv = _mm_loadu_si128((const __m128i *)(dst + x));
        __m128i dl = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(dv, zero), vi), 8);
        __m128i dh = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(dv, zero), vi), 8);
        _mm_storeu_si128((__m128i *)(dst + x), _mm_packus_epi16(dl, dh));
    }
    for (; x < n; x++) {
        dst[x] = darken(dst[x], a);
    }
}

static void draw_shadow(const Window *w, Rect clip)
{
    Rect sh = rect_move(w->r, 0, SHADOW_DY);

    Rect a = rect_and(rect_grow(sh, SHADOW), clip);
    if (rect_empty(a)) {
        return;
    }

    const u8 *lut = (w == s_focus || (w->flags & WF_POPUP)) ? s_shadow_hi : s_shadow_lo;
    i32 cx0 = sh.x0 + RADIUS, cx1 = sh.x1 - RADIUS, cy0 = sh.y0 + RADIUS, cy1 = sh.y1 - RADIUS;
    for (i32 y = a.y0; y < a.y1; y++) {
        i32 dy = y < cy0 ? cy0 - y : y >= cy1 ? y - cy1 + 1 : 0;
        const u8 *row = lut + dy * SH_K;
        u32 *p = s_back.px + (i64)y * s_back.pitch;
        i32 x = a.x0, e;
        for (e = a.x1 < cx0 ? a.x1 : cx0; x < e; x++) {
            if (row[cx0 - x]) {
                p[x] = darken(p[x], row[cx0 - x]);
            }
        }

        e = a.x1 < cx1 ? a.x1 : cx1;
        if (x < e) {
            /* Between the corners the window itself covers every row it spans. */
            if (row[0] && (y < w->r.y0 || y >= w->r.y1)) {
                darken_row_sse2(p + x, e - x, row[0]);
            }

            x = e;
        }

        for (; x < a.x1; x++) {
            if (row[x - cx1 + 1]) {
                p[x] = darken(p[x], row[x - cx1 + 1]);
            }
        }
    }
}

static void draw_body(const Window *w, Rect clip)
{
    if (w->alpha == 0) {
        return;
    }

    Rect a = rect_and(w->r, clip);
    if (rect_empty(a)) {
        return;
    }

    if (w->flags & WF_ALPHA) {
        u32 wa = w->alpha;
        for (i32 y = a.y0; y < a.y1; y++) {
            const u32 *src = w->surf.px + (i64)(y - w->r.y0) * w->surf.pitch - w->r.x0;
            u32 *dst = s_back.px + (i64)y * s_back.pitch;
            for (i32 x = a.x0; x < a.x1; x++) {
                u32 sp = src[x];

                u32 sa = sp >> 24;
                if (sa == 0) {
                    continue;
                }

                u32 sr = (sp >> 16) & 0xFFu, sg = (sp >> 8) & 0xFFu, sb = sp & 0xFFu;

                if (wa < 255u) {
                    sa = (sa * wa + 127u) / 255u;
                    sr = (sr * wa + 127u) / 255u;
                    sg = (sg * wa + 127u) / 255u;
                    sb = (sb * wa + 127u) / 255u;

                    if (sa == 0) {
                        continue;
                    }
                }

                if (sa == 255u) {
                    dst[x] = (sr << 16) | (sg << 8) | sb;
                } else {
                    u32 inv = 256u - (sa + (sa >> 7));
                    u32 dp = dst[x];
                    u32 r = sr + ((((dp >> 16) & 0xFFu) * inv + 128u) >> 8);
                    u32 g = sg + ((((dp >> 8) & 0xFFu) * inv + 128u) >> 8);
                    u32 b = sb + (((dp & 0xFFu) * inv + 128u) >> 8);

                    if (r > 255u) {
                        r = 255u;
                    }

                    if (g > 255u) {
                        g = 255u;
                    }

                    if (b > 255u) {
                        b = 255u;
                    }

                    dst[x] = (r << 16) | (g << 8) | b;
                }
            }
        }
        return;
    }

    if (w->alpha < 255u || w->has_colorkey) {
        u32 wa = w->alpha;
        u32 ck = w->colorkey & 0xFFFFFFu;
        int has_ck = w->has_colorkey != 0;
        for (i32 y = a.y0; y < a.y1; y++) {
            const u32 *src = w->surf.px + (i64)(y - w->r.y0) * w->surf.pitch - w->r.x0;
            u32 *dst = s_back.px + (i64)y * s_back.pitch;

            if (!has_ck && wa < 255u) {
                blend_row_sse2(dst + a.x0, src + a.x0, a.x1 - a.x0, wa);
            } else {
                for (i32 x = a.x0; x < a.x1; x++) {
                    u32 sp = src[x] & 0xFFFFFFu;
                    if (has_ck && sp == ck) {
                        continue;
                    }

                    dst[x] = wa == 255u ? sp : gfx_mix(sp, dst[x], wa);
                }
            }
        }
        return;
    }

    int glass = (w->flags & WF_GLASS) != 0;
    u32 galpha = (w->flags & WF_POPUP) ? 232 : 216;

    if (!shaped(w)) {
        if (!glass) {
            gfx_blit(&s_back, NULL, a.x0, a.y0, &w->surf, rect_move(a, -w->r.x0, -w->r.y0));
            return;
        }

        for (i32 y = a.y0; y < a.y1; y++) {
            const u32 *src = w->surf.px + (i64)(y - w->r.y0) * w->surf.pitch - w->r.x0;
            u32 *dst = s_back.px + (i64)y * s_back.pitch;
            blend_row_sse2(dst + a.x0, src + a.x0, a.x1 - a.x0, galpha);
        }
        return;
    }

    u32 border = window_border_color(w);
    for (i32 y = a.y0; y < a.y1; y++) {
        const u32 *src =
            w->surf.px + (i64)(y - w->r.y0) * w->surf.pitch - w->r.x0; /* indexed by screen x */
        u32 *dst = s_back.px + (i64)y * s_back.pitch;

        i32 j = y - w->r.y0 < RADIUS       ? y - w->r.y0
                : w->r.y1 - 1 - y < RADIUS ? w->r.y1 - 1 - y
                                           : -1;
        if (j < 0) {
            if (!glass) {
                __movsd((unsigned long *)(dst + a.x0), (const unsigned long *)(src + a.x0),
                        (usize)(a.x1 - a.x0));
            } else {
                blend_row_sse2(dst + a.x0, src + a.x0, a.x1 - a.x0, galpha);
            }

            continue;
        }

        /* A corner row: the two ends are blended through the corner mask,
           with the border drawn along the curve. */
        i32 m0 = w->r.x0 + RADIUS, m1 = w->r.x1 - RADIUS;
        for (i32 x = a.x0; x < a.x1 && x < m0; x++) {
            i32 k = j * RADIUS + (x - w->r.x0);
            if (s_corner[k]) {
                u32 body = glass ? gfx_mix(src[x], dst[x], galpha) : src[x];
                dst[x] = gfx_mix(gfx_mix(border, body, s_ring[k]), dst[x], s_corner[k]);
            }
        }

        i32 c0 = a.x0 > m0 ? a.x0 : m0, c1 = a.x1 < m1 ? a.x1 : m1;
        if (c0 < c1) {
            if (!glass) {
                __movsd((unsigned long *)(dst + c0), (const unsigned long *)(src + c0),
                        (usize)(c1 - c0));
            } else {
                blend_row_sse2(dst + c0, src + c0, c1 - c0, galpha);
            }
        }

        for (i32 x = a.x0 > m1 ? a.x0 : m1; x < a.x1; x++) {
            i32 k = j * RADIUS + (w->r.x1 - 1 - x);
            if (s_corner[k]) {
                u32 body = glass ? gfx_mix(src[x], dst[x], galpha) : src[x];
                dst[x] = gfx_mix(gfx_mix(border, body, s_ring[k]), dst[x], s_corner[k]);
            }
        }
    }
}

static void draw_window(const Window *w, Rect clip)
{
    if (w->alpha == 0) {
        return;
    }

    if (shaped(w) && w->alpha == 255 && !w->has_colorkey) {
        draw_shadow(w, clip);
    }

    draw_body(w, clip);
}

/* Rebuild rectangle r of the back buffer from windows s_z[0..k] and the
   wallpaper. The topmost window touching r is drawn last; the part of r
   under its opaque core is not painted by anything below it. */
static void paint(Rect r, int k)
{
    for (; k >= 0; k--) {
        if (shown(s_z[k]) && !rect_empty(rect_and(extent(s_z[k]), r))) {
            break;
        }
    }

    if (k < 0) {
        gfx_blit(&s_back, NULL, r.x0, r.y0, desktop_wallpaper(), r);
        return;
    }

    const Window *w = s_z[k];

    Rect core = rect_and(opaque_core(w), r);
    if (rect_empty(core)) {
        paint(r, k - 1);
        draw_window(w, r);
        return;
    }

    Rect part[4] = {
        {r.x0, r.y0, r.x1, core.y0},       /* above the core */
        {r.x0, core.y1, r.x1, r.y1},       /* below */
        {r.x0, core.y0, core.x0, core.y1}, /* left */
        {core.x1, core.y0, r.x1, core.y1}, /* right */
    };
    for (int i = 0; i < 4; i++) {
        if (rect_empty(part[i])) {
            continue;
        }

        paint(part[i], k - 1);
        draw_window(w, part[i]);
    }
    draw_body(w, core);
}

/* ------------------------------------------------- stale back buffer
   A band presented straight from a window surface leaves the back buffer
   behind the screen there. Such bands are listed in s_stale; anything that
   reads the back buffer first repaints the stale parts it needs. The list
   is changed only under the BKL, and only the window manager thread adds
   to it. */

static int contains(Rect a, Rect b) /* b lies inside a */
{
    return b.x0 >= a.x0 && b.y0 >= a.y0 && b.x1 <= a.x1 && b.y1 <= a.y1;
}

/* Record b as stale. A band that continues the last entry downwards is
   merged into it; entries inside b are dropped. 0 = no room: the caller
   paints b into the back buffer instead. */
static int stale_add(Rect b)
{
    int n = s_nstale, k = 0;
    if (n && s_stale[n - 1].x0 == b.x0 && s_stale[n - 1].x1 == b.x1 && s_stale[n - 1].y1 == b.y0) {
        b.y0 = s_stale[--n].y0;
    }

    for (int i = 0; i < n; i++) {
        if (!contains(b, s_stale[i])) {
            s_stale[k++] = s_stale[i];
        }
    }

    if (k == MAX_STALE) {
        return 0;
    }

    s_stale[k++] = b;
    s_nstale = k;
    return 1;
}

/* Rectangle b of the back buffer has just been painted: remove it from the
   stale list (an entry it cuts is split into at most four parts; a part
   that finds no room is painted at once). */
static void back_fresh(Rect b)
{
    for (int i = 0; i < s_nstale;) {
        Rect s = s_stale[i], o = rect_and(s, b);

        if (rect_empty(o)) {
            i++;
            continue;
        }

        s_stale[i] = s_stale[--s_nstale];
        Rect part[4] = {
            {s.x0, s.y0, s.x1, o.y0},
            {s.x0, o.y1, s.x1, s.y1},
            {s.x0, o.y0, o.x0, o.y1},
            {o.x1, o.y0, s.x1, o.y1},
        };
        for (int k = 0; k < 4; k++) {
            if (rect_empty(part[k])) {
                continue;
            }

            if (s_nstale < MAX_STALE) {
                s_stale[s_nstale++] = part[k];
            } else {
                paint(part[k], s_nz - 1);
            }
        }
    }
}

/* Make rectangle r of the back buffer match the windows again. */
static void back_repair(Rect r)
{
    for (int i = 0; i < s_nstale; i++) {
        Rect a = rect_and(s_stale[i], r);
        if (rect_empty(a)) {
            continue;
        }

        paint(a, s_nz - 1);
        back_fresh(a);
        i = -1;
    }
}

/* -------------------------------------------------------------- present */

static Cur cursor_now(void)
{
    Cur c;
    c.shape = s_shape;
    c.r = s_cur_hidden ? rect(0, 0, 0, 0)
                       : rect_wh(s_mx - k_hot[s_shape][0], s_my - k_hot[s_shape][1], CUR, CUR);
    return c;
}

static int cur_same(const Cur *a, const Cur *b)
{
    return a->shape == b->shape && !memcmp(&a->r, &b->r, sizeof a->r);
}

/* For an RGBX framebuffer: dst[x] = src[x] with red and blue exchanged and
   bits 24-31 cleared, 4 pixels per step with SSE2. dst may be src. */
static void swap_rb_row(u32 *dst, const u32 *src, i32 n)
{
    const __m128i green = _mm_set1_epi32(0xFF00), low = _mm_set1_epi32(0xFF);
    i32 x = 0;
    for (; x + 4 <= n; x += 4) {
        __m128i v = _mm_loadu_si128((const __m128i *)(src + x));
        __m128i rb = _mm_or_si128(_mm_and_si128(_mm_srli_epi32(v, 16), low),
                                  _mm_slli_epi32(_mm_and_si128(v, low), 16));
        _mm_storeu_si128((__m128i *)(dst + x), _mm_or_si128(_mm_and_si128(v, green), rb));
    }
    for (; x < n; x++) {
        dst[x] = (src[x] & 0xFF00) | (src[x] >> 16 & 0xFF) | (src[x] & 0xFF) << 16;
    }
}

/* Copy screen rectangle r (inside the screen) to the framebuffer from src,
   whose pixel (sx, sy) is the screen pixel (r.x0, r.y0), with the cursor c
   laid over it. Called by the window manager thread only: s_line is its
   own. Reads src, s_cursor and g_boot; writes s_line and the framebuffer. */
static void present(Rect r, const Surface *src, i32 sx, i32 sy, const Cur *c, i32 ox, i32 oy)
{
    if (ox < 0 || oy < 0 || ox >= s_fb.w || oy >= s_fb.h) {
        return;
    }

    Rect cr = rect_and(r, rect(0, 0, s_fb.w - ox, s_fb.h - oy));
    if (rect_empty(cr)) {
        return;
    }

    sx += cr.x0 - r.x0;
    sy += cr.y0 - r.y0;
    r = cr;

    i32 n = r.x1 - r.x0;
    if (n <= 0 || n > MAX_SCR_W) {
        return;
    }

    if (sx < 0 || sy < 0 || sx + n > src->w || sy + (r.y1 - r.y0) > src->h) {
        return;
    }

    int cx = r.x0 < c->r.x1 && r.x1 > c->r.x0;
    for (i32 y = r.y0; y < r.y1; y++) {
        const u32 *row = src->px + (i64)(sy + y - r.y0) * src->pitch + sx;

        int over = cx && y >= c->r.y0 && y < c->r.y1;
        if (over) {
            memcpy(s_line, row, (usize)n * 4);
            row = s_line;
            const u32 *img = s_cursor[c->shape] + (y - c->r.y0) * CUR;
            i32 x0 = r.x0 > c->r.x0 ? r.x0 : c->r.x0, x1 = r.x1 < c->r.x1 ? r.x1 : c->r.x1;
            for (i32 x = x0; x < x1; x++) {
                u32 cp = img[x - c->r.x0];

                u32 ca = cp >> 24;
                if (ca == 255) {
                    s_line[x - r.x0] = cp & 0xFFFFFF;
                } else if (ca) {
                    s_line[x - r.x0] = gfx_mix(cp & 0xFFFFFF, s_line[x - r.x0], ca);
                }
            }
        }

        if (!g_boot.fb_bgr) { /* RGBX framebuffer: one pass from the source row */
            swap_rb_row(s_line, row, n);
            row = s_line;
        }

        __movsd((unsigned long *)(s_fb.px + (i64)(y + oy) * s_fb.pitch + (r.x0 + ox)),
                (const unsigned long *)row, (usize)n);
    }
}

/* Present r from the back buffer, with the BKL held. */
static void present_back(Rect r, const Cur *c)
{
    r = rect_and(r, rect(0, 0, g_scr_w, g_scr_h));
    if (rect_empty(r)) {
        return;
    }

    back_repair(r);
    present(r, &s_back, r.x0, r.y0, c, s_fb_ox, s_fb_oy);
}

static void cursor_update(void)
{
    Cur c = cursor_now();
    if (cur_same(&c, &s_cur_drawn)) {
        return;
    }

    present_back(s_cur_drawn.r, &c);
    present_back(c.r, &c);
    s_cur_drawn = c;
}

static void clamp_cursor(void)
{
    i32 x0 = s_has_clip ? s_clip.x0 : 0, y0 = s_has_clip ? s_clip.y0 : 0;
    i32 x1 = s_has_clip ? s_clip.x1 : g_scr_w, y1 = s_has_clip ? s_clip.y1 : g_scr_h;

    if (x0 < 0) {
        x0 = 0;
    }

    if (y0 < 0) {
        y0 = 0;
    }

    if (x1 > g_scr_w) {
        x1 = g_scr_w;
    }

    if (y1 > g_scr_h) {
        y1 = g_scr_h;
    }

    if (x1 <= x0) {
        x1 = x0 + 1;
    }

    if (y1 <= y0) {
        y1 = y0 + 1;
    }

    if (s_mx < x0) {
        s_mx = x0;
    }

    if (s_my < y0) {
        s_my = y0;
    }

    if (s_mx >= x1) {
        s_mx = x1 - 1;
    }

    if (s_my >= y1) {
        s_my = y1 - 1;
    }

    s_input.p.cursor = (u64)(u32)s_mx | (u64)(u32)s_my << 32;
}

int wm_map_input_page(void)
{
    return vm_map_phys(SHARED_INPUT_VA, (u64)&s_input, 1, PTE_NX | VM_CACHE_WB);
}

/* Key or mouse button vk went down or up (input.c, on_mouse). Every key-down
   event counts as a press, as in Windows; only one that finds the key up flips
   the toggle bit. */
void wm_input_key(u8 vk, int down)
{
    u32 k = s_input.p.key[vk];

    if (!down) {
        k &= ~UKEY_DOWN;
    } else {
        k = (((k & UKEY_DOWN) ? k : k ^ UKEY_TOGGLED) & ~UKEY_PRESSES) | ((k + 1) & UKEY_PRESSES) |
            UKEY_DOWN;
    }

    s_input.p.key[vk] = k;
}

/* The input page's key state in the GetKeyboardState format: 0x80 held, 0x01 toggled. */
void wm_key_snapshot(u8 ks[256])
{
    for (int vk = 0; vk < 256; vk++) {
        u32 k = s_input.p.key[vk];
        ks[vk] = (u8)((k & UKEY_DOWN ? 0x80 : 0) | (k & UKEY_TOGGLED ? 1 : 0));
    }
}

void wm_set_cursor_pos(i32 x, i32 y)
{
    s_mx = x;
    s_my = y;
    clamp_cursor();
    sched_wake(&s_chan); /* the window manager thread draws the cursor */
}

void wm_set_cursor_visible(int visible)
{
    int hid = !visible;
    if (s_cur_hidden == hid) {
        return;
    }

    s_cur_hidden = hid;
    sched_wake(&s_chan);
}

void wm_set_clip(const Rect *r)
{
    if (!r || rect_empty(*r)) {
        s_has_clip = 0;
        return;
    }

    s_clip = rect_and(*r, rect(0, 0, g_scr_w, g_scr_h));
    s_has_clip = !rect_empty(s_clip);
    clamp_cursor();
    sched_wake(&s_chan);
}

void wm_get_clip(Rect *r)
{
    if (!r) {
        return;
    }

    *r = s_has_clip ? s_clip : rect(0, 0, g_scr_w, g_scr_h);
}

/* ---------------------------------------------------------------- stack */

static void send(Window *w, WmEvent *e)
{
    if (w && w->used && w->handler) {
        w->handler(w, e);
    }
}

static int z_index(const Window *w)
{
    for (int i = 0; i < s_nz; i++) {
        if (s_z[i] == w) {
            return i;
        }
    }
    return -1;
}

static void raise_one(Window *w)
{
    int i = z_index(w), top = s_nz - 1;
    if (i < 0) {
        return;
    }

    /* CAPGPU-4: kernel WF_SYSTEM_PANEL always stays above every non-panel window
       (including ring-3 WS_EX_TOPMOST popups) so panels and secure prompts cannot be covered. */
    if (!(w->flags & WF_SYSTEM_PANEL)) {
        while (top > i && (s_z[top]->flags & WF_SYSTEM_PANEL)) {
            top--;
        }
    }

    if (!(w->flags & (WF_TOPMOST | WF_SYSTEM_PANEL))) {
        while (top > i && (s_z[top]->flags & WF_TOPMOST)) {
            top--;
        }
    }

    if (i == top) {
        return;
    }

    memmove(&s_z[i], &s_z[i + 1], (usize)(top - i) * sizeof s_z[0]);
    s_z[top] = w;

    if (shown(w)) {
        add_dirty(extent(w));
    }
}

static void raise(Window *w)
{
    raise_one(w);
    /* Keep owned top-level dialogs/bubbles above their owner window (Win32 rule). */
    Window *owned[MAX_WIN];
    int n = 0;
    for (int i = 0; i < s_nz; i++) {
        if (s_z[i] != w && s_z[i]->owner_win == w && shown(s_z[i])) {
            owned[n++] = s_z[i];
        }
    }
    for (int i = 0; i < n; i++) {
        raise_one(owned[i]);
    }
}

static void drop_app_capture(void)
{
    Window *c = s_app_capture;
    if (!c) {
        return;
    }

    s_app_capture = NULL;

    if (c->used) {
        WmEvent e = {WE_CAPTURE_LOST};
        send(c, &e);
    }
}

void wm_set_app_capture(Window *w) { s_app_capture = (w && w->used) ? w : NULL; }

void wm_set_custom_frame(Window *w, int custom)
{
    if (!w || !w->used) {
        return;
    }

    u32 old = w->flags;

    if (custom) {
        w->flags = (w->flags & ~WF_DECOR) | WF_CUSTOM_FRAME;
    } else {
        w->flags = (w->flags & ~WF_CUSTOM_FRAME) | WF_DECOR;
    }

    if (w->flags == old) {
        return;
    }

    if (w->flags & WF_DECOR) {
        draw_decor(w);
    } else {
        gfx_fill(&w->surf, NULL,
                 rect(0, 0, w->surf.w, WM_TITLE_H < w->surf.h ? WM_TITLE_H : w->surf.h),
                 (w->flags & WF_ALPHA) ? 0u : w->bg);
    }

    win_mark_surf_dirty(w, 0, w->surf.h);

    if (shown(w)) {
        add_dirty(extent(w));
    }
}

void wm_begin_drag(Window *w, int resize, int edges)
{
    if (!w || !w->used || !shown(w) || !(s_btn & 1)) {
        return;
    }

    if (!resize) {
        if (w->maximized) {
            i32 ow = w->restore.x1 - w->restore.x0;
            wm_toggle_max(w);

            if (ow > 0) {
                i32 nx = s_mx - ow / 2;
                if (nx < 0) {
                    nx = 0;
                }

                if (nx + ow > g_scr_w) {
                    nx = g_scr_w - ow;
                }

                wm_move(w, nx, 0);
            }
        }

        drop_app_capture();
        s_capture = NULL;
        s_drag = DRAG_MOVE;
        s_drag_win = w;
        s_drag_mx = s_mx;
        s_drag_my = s_my;
        s_drag_start = w->r;
    } else if ((w->flags & WF_RESIZE) && !w->maximized && (edges & 15)) {
        drop_app_capture();
        s_capture = NULL;
        s_drag = DRAG_RESIZE;
        s_drag_edges = edges & 15;
        s_drag_win = w;
        s_drag_mx = s_mx;
        s_drag_my = s_my;
        s_drag_start = w->r;
    }
}

void wm_clear_app_capture(struct Process *owner)
{
    if (s_app_capture && (!owner || s_app_capture->owner == owner)) {
        s_app_capture = NULL;
    }
}

static void set_focus(Window *w)
{
    Window *old = s_focus;
    WmEvent e = {WE_FOCUS};

    if (w == old) {
        return;
    }

    if (s_app_capture && (!w || w->owner != s_app_capture->owner)) {
        drop_app_capture();
    }

    s_focus = w;
    redecorate(old);
    redecorate(w);
    send(old, &e);
    e.down = 1;

    if (s_focus == w) {
        send(w, &e);
    }

    desktop_windows_changed();
}

/* The topmost window that can take the focus, other than skip. */
static Window *focus_candidate(const Window *skip)
{
    for (int i = s_nz - 1; i >= 0; i--) {
        if (s_z[i] != skip && shown(s_z[i]) && !(s_z[i]->flags & (WF_NOFOCUS | WF_POPUP))) {
            return s_z[i];
        }
    }
    return NULL;
}

void wm_raise(Window *w)
{
    if (w && w->used) {
        raise(w);
    }
}

void wm_focus(Window *w)
{
    if (!w || !w->used) {
        set_focus(NULL);
        return;
    }

    if (w->minimized || !w->visible) {
        w->minimized = 0;
        w->visible = 1;
        add_dirty(extent(w));
    }

    raise(w);

    if (!(w->flags & WF_NOFOCUS)) {
        set_focus(w);
    }
}

Window *wm_focused(void) { return s_focus; }

Window *wm_window_at(i32 x, i32 y)
{
    for (int i = s_nz - 1; i >= 0; i--) {
        if (shown(s_z[i]) && rect_has(s_z[i]->r, x, y)) {
            return s_z[i];
        }
    }
    return NULL;
}

Window *wm_next(Window *prev)
{
    for (Window *w = prev ? prev + 1 : s_win; w < s_win + MAX_WIN; w++) {
        if (w->used) {
            return w;
        }
    }
    return NULL;
}

void wm_cursor_pos(i32 *x, i32 *y)
{
    *x = s_mx;
    *y = s_my;
}

void wm_raw_mouse_totals(i64 *dx, i64 *dy, i64 *dz)
{
    if (dx) {
        *dx = s_raw_dx;
    }

    if (dy) {
        *dy = s_raw_dy;
    }

    if (dz) {
        *dz = s_raw_dz;
    }
}

static int win_surf_alloc(Window *w, i32 W, i32 H, u32 flags)
{
    int idx = (int)(w - s_win);

    if (W < 1) {
        W = 1;
    }

    if (H < 1) {
        H = 1;
    }

    if (W > MAX_SCR_W) {
        W = MAX_SCR_W;
    }

    if (H > MAX_SCR_W) {
        H = MAX_SCR_W;
    }

    i32 cw = W, ch = H;

    if (flags & WF_RESIZE) {
        cw = (W + 127) & ~127;
        ch = (H + 127) & ~127;

        if (cw > MAX_SCR_W) {
            cw = MAX_SCR_W;
        }

        if (ch > MAX_SCR_W) {
            ch = MAX_SCR_W;
        }
    }

    Surface s;

    if (!gfx_alloc(&s, cw, ch)) {
        if (cw == W && ch == H) {
            return 0;
        }

        cw = W;

        ch = H;
        if (!gfx_alloc(&s, cw, ch)) {
            return 0;
        }
    }

    s.w = W;
    s.h = H;
    s.pitch = cw;
    w->surf = s;
    s_cap[idx].cap_w = cw;
    s_cap[idx].cap_h = ch;
    return 1;
}

static void win_surf_free(Window *w)
{
    int idx = (int)(w - s_win);

    if (w->surf.px) {
        Surface s = w->surf;
        s.w = s_cap[idx].cap_w;
        s.h = s_cap[idx].cap_h;
        w->surf.px = NULL;

        if (s_wm_uploading_win == w) {
            wm_gpu_defer_surf_free(s);
        } else {
            gfx_free(&s);
        }
    }

    s_cap[idx].cap_w = s_cap[idx].cap_h = 0;
}

Window *wm_create(const char *title, i32 x, i32 y, i32 cw, i32 ch, u32 flags, WmHandler handler,
                  void *user, struct Process *owner)
{
    static int cascade;
    Window *w = NULL;
    for (int i = 0; i < MAX_WIN && !w; i++) {
        if (!s_win[i].used) {
            w = &s_win[i];
        }
    }

    if (!w && g_gui) {
        limit_full(owner, LIM_TOPWIN, MAX_WIN);
    }

    if (!w || !g_gui) {
        return NULL;
    }

    limit_used(owner, LIM_TOPWIN, (u32)(w - s_win) + 1, MAX_WIN);

    if (cw < 1) {
        cw = 1;
    }

    if (ch < 1) {
        ch = 1;
    }

    if (cw > MAX_SCR_W) {
        cw = MAX_SCR_W;
    }

    if (ch > MAX_SCR_W) {
        ch = MAX_SCR_W;
    }

    i32 W = cw + ((flags & WF_DECOR) ? 2 * WM_BORDER : 0);
    i32 H = ch + ((flags & WF_DECOR) ? WM_TITLE_H + WM_BORDER : 0);

    if (W > MAX_SCR_W) {
        W = MAX_SCR_W;
    }

    if (H > MAX_SCR_W) {
        H = MAX_SCR_W;
    }

    memset(w, 0, sizeof *w);

    if (!win_surf_alloc(w, W, H, flags)) {
        return NULL;
    }

    if (x < 0 || y < 0) { /* cascade new windows down the screen */
        x = 90 + cascade * 34;
        y = 30 + cascade * 30;
        cascade = (cascade + 1) % 8;

        if (x + W > g_scr_w) {
            x = g_scr_w - W > 0 ? g_scr_w - W : 0;
        }

        if (y + H > g_scr_h - PANEL_H) {
            y = g_scr_h - PANEL_H - H > 0 ? g_scr_h - PANEL_H - H : 0;
        }
    }

    w->used = 1;
    w->flags = flags;
    w->alpha = 255;
    w->r = rect_wh(x, y, W, H);
    w->bg = C_BASE;
    w->handler = handler;
    w->user = user;
    w->owner = owner;
    w->min_w = 120;
    w->min_h = 40;
    kstrlcpy(w->title, title ? title : "", sizeof w->title);
    gfx_fill(&w->surf, NULL, rect(0, 0, W, H), w->bg);
    draw_decor(w);
    win_mark_surf_dirty(w, 0, H);
    /* On top of its class: above every normal window, below topmost ones
       unless it is topmost itself; non-panel windows always stay below WF_SYSTEM_PANEL. */
    int at = s_nz;

    if (!(flags & WF_SYSTEM_PANEL)) {
        while (at > 0 && (s_z[at - 1]->flags & WF_SYSTEM_PANEL)) {
            at--;
        }
    }

    if (!(flags & (WF_TOPMOST | WF_SYSTEM_PANEL))) {
        while (at > 0 && (s_z[at - 1]->flags & WF_TOPMOST)) {
            at--;
        }
    }

    memmove(&s_z[at + 1], &s_z[at], (usize)(s_nz - at) * sizeof s_z[0]);
    s_z[at] = w;
    s_nz++;
    return w;
}

void wm_destroy(Window *w)
{
    WmEvent e = {WE_DESTROY};
    int i;

    if (!w || !w->used) {
        return;
    }

    send(w, &e);

    if (!w->used || (i = z_index(w)) < 0) {
        return;
    }

    if (shown(w)) {
        add_dirty(extent(w));
    }

    memmove(&s_z[i], &s_z[i + 1], (usize)(s_nz - 1 - i) * sizeof s_z[0]);
    s_nz--;
    w->used = 0;
    for (int j = 0; j < MAX_WIN; j++) {
        if (s_win[j].used && s_win[j].owner_win == w) {
            s_win[j].owner_win = NULL;
        }
    }

    if (w->gpu_surf.active || w->gpu_surf.has_pend || w->gpu_surf.has_next) {
        memset(&w->gpu_surf, 0, sizeof w->gpu_surf);
        gpudev_display()->bump_geom_gen();
        sched_wake(&s_gpu_present_chan);
    }

    win_gpu_mirror_free(w);
    win_surf_free(w);

    if (s_capture == w) {
        s_capture = NULL;
    }

    if (s_app_capture == w) {
        s_app_capture = NULL;
    }

    if (s_hover == w) {
        s_hover = NULL;
    }

    if (s_press_win == w) {
        s_press_win = NULL;
    }

    if (s_btn_hover_win == w) {
        s_btn_hover_win = NULL;
        s_btn_hover_zone = Z_NONE;
    }

    if (s_click_win == w) {
        s_click_win = NULL;
    }

    if (s_drag_win == w) {
        s_drag = DRAG_NONE;
    }

    if (s_focus == w) {
        s_focus = NULL;
        set_focus(focus_candidate(NULL));
    }

    desktop_windows_changed();
}

void wm_destroy_owned(struct Process *p)
{
    if (s_disp_confirm_owner == p) {
        s_disp_confirm_owner = NULL;
    }

    for (int i = 0; i < MAX_WIN; i++) {
        if (s_win[i].used && s_win[i].owner == p) {
            wm_destroy(&s_win[i]);
        }
    }
}

void wm_show(Window *w, int show)
{
    if (!w->used || (w->visible == !!show && !(show && w->minimized))) {
        return;
    }

    if (shown(w)) {
        add_dirty(extent(w));
    }

    w->visible = !!show;

    if (show) {
        w->minimized = 0;
    }

    if (shown(w)) {
        add_dirty(extent(w));
    }

    if (!show && s_app_capture == w) {
        s_app_capture = NULL;
    }

    if (!show && s_focus == w) {
        set_focus(focus_candidate(w));
    }

    desktop_windows_changed();
}

void wm_minimize(Window *w)
{
    if (!w->used || !shown(w)) {
        return;
    }

    add_dirty(extent(w));
    w->minimized = 1;

    if (s_app_capture == w) {
        drop_app_capture();
    }

    if (s_focus == w) {
        set_focus(focus_candidate(w));
    }

    desktop_windows_changed();
}

void wm_set_title(Window *w, const char *title)
{
    if (!w->used) {
        return;
    }

    kstrlcpy(w->title, title, sizeof w->title);

    if (w->flags & WF_DECOR) {
        draw_decor(w);
        win_mark_surf_dirty(w, 0, WM_TITLE_H);

        if (shown(w)) {
            add_dirty(rect(w->r.x0, w->r.y0, w->r.x1, w->r.y0 + WM_TITLE_H));
        }
    }

    desktop_windows_changed();
}

void wm_move(Window *w, i32 x, i32 y)
{
    if (!w->used || (x == w->r.x0 && y == w->r.y0)) {
        return;
    }

    if (shown(w)) {
        add_dirty(extent(w));
    }

    w->r = rect_move(w->r, x - w->r.x0, y - w->r.y0);

    if (shown(w)) {
        add_dirty(extent(w));
    }

    WmEvent e = {WE_MOVE, w->r.x0, w->r.y0};
    send(w, &e);
}

/* Give the window the outer rectangle nr, keeping what fits of its old
   content; the client is told to repaint. Reuses the backing surface while
   nr fits inside its spare capacity. */
static void apply_rect(Window *w, Rect nr)
{
    i64 w64 = (i64)nr.x1 - (i64)nr.x0, h64 = (i64)nr.y1 - (i64)nr.y0;
    if (w64 < 1 || h64 < 1) {
        return;
    }

    if (w64 > MAX_SCR_W) {
        w64 = MAX_SCR_W;
        nr.x1 = nr.x0 + MAX_SCR_W;
    }

    if (h64 > MAX_SCR_W) {
        h64 = MAX_SCR_W;
        nr.y1 = nr.y0 + MAX_SCR_W;
    }

    i32 W = (i32)w64, H = (i32)h64;
    if (W == w->r.x1 - w->r.x0 && H == w->r.y1 - w->r.y0) {
        wm_move(w, nr.x0, nr.y0);
        return;
    }

    int idx = (int)(w - s_win);
    int moved = (nr.x0 != w->r.x0 || nr.y0 != w->r.y0);
    Rect oc = client_local(w), old = extent(w);

    if (W <= s_cap[idx].cap_w && H <= s_cap[idx].cap_h) {
        w->surf.w = W;
        w->surf.h = H;
        w->r = nr;
        Rect nc = client_local(w);
        u32 fill_bg = (w->flags & WF_ALPHA) ? 0u : w->bg;

        if (nc.x1 > oc.x1) {
            gfx_fill(&w->surf, NULL, rect(oc.x1, nc.y0, nc.x1, nc.y1), fill_bg);
        }

        if (nc.y1 > oc.y1) {
            gfx_fill(&w->surf, NULL, rect(nc.x0, oc.y1, nc.x1, nc.y1), fill_bg);
        }

        draw_decor(w);
        win_mark_surf_dirty(w, 0, H);

        if (shown(w)) {
            add_dirty(old);
            add_dirty(extent(w));
        }

        WmEvent e = {WE_RESIZE, nc.x1 - nc.x0, nc.y1 - nc.y0};
        e.buttons = (u32)moved;
        send(w, &e);
        return;
    }

    Surface os = w->surf;
    i32 ocap_w = s_cap[idx].cap_w, ocap_h = s_cap[idx].cap_h;

    if (!win_surf_alloc(w, W, H, w->flags)) {
        w->surf = os;
        s_cap[idx].cap_w = ocap_w;
        s_cap[idx].cap_h = ocap_h;
        return;
    }

    w->r = nr;
    Rect nc = client_local(w);
    gfx_fill(&w->surf, NULL, rect(0, 0, W, H), (w->flags & WF_ALPHA) ? 0u : w->bg);
    gfx_blit(&w->surf, &nc, nc.x0, nc.y0, &os, oc);
    os.w = ocap_w;
    os.h = ocap_h;

    if (s_wm_uploading_win == w) {
        wm_gpu_defer_surf_free(os);
    } else {
        gfx_free(&os);
    }

    win_gpu_mirror_free(w);
    draw_decor(w);
    win_mark_surf_dirty(w, 0, H);

    if (shown(w)) {
        add_dirty(old);
        add_dirty(extent(w));
    }

    WmEvent e = {WE_RESIZE, nc.x1 - nc.x0, nc.y1 - nc.y0};
    e.buttons = (u32)moved;
    send(w, &e);
}

void wm_resize(Window *w, i32 cw, i32 ch)
{
    if (!w->used) {
        return;
    }

    if (cw < 1) {
        cw = 1;
    }

    if (ch < 1) {
        ch = 1;
    }

    if (cw > MAX_SCR_W) {
        cw = MAX_SCR_W;
    }

    if (ch > MAX_SCR_W) {
        ch = MAX_SCR_W;
    }

    Rect c = client_local(w);
    i32 dw = cw - (c.x1 - c.x0), dh = ch - (c.y1 - c.y0);
    w->has_pending = 0;
    apply_rect(w, rect(w->r.x0, w->r.y0, w->r.x1 + dw, w->r.y1 + dh));
}

void wm_toggle_max(Window *w)
{
    if (!w->used || !(w->flags & WF_RESIZE)) {
        return;
    }

    Rect to = w->restore;

    if (shown(w)) {
        add_dirty(extent(w));
    }

    if (!w->maximized) {
        w->restore = w->r;
        to = rect(0, 0, g_scr_w, g_scr_h - PANEL_H);
    }

    w->maximized = !w->maximized;
    w->has_pending = 0;
    apply_rect(w, to);

    if (shown(w)) {
        add_dirty(extent(w));
    }
}

/* ---------------------------------------------------------------- mouse */

static Window *hit_test(i32 x, i32 y, int *zone)
{
    for (int i = s_nz - 1; i >= 0; i--) {
        Window *w = s_z[i];
        if (!shown(w) || w->alpha == 0) {
            continue;
        }

        int sizable =
            (w->flags & (WF_DECOR | WF_CUSTOM_FRAME)) && (w->flags & WF_RESIZE) && !w->maximized;
        if (!rect_has(sizable ? rect_grow(w->r, GRAB) : w->r, x, y)) {
            continue;
        }

        i32 lx = x - w->r.x0, ly = y - w->r.y0, W = w->r.x1 - w->r.x0, H = w->r.y1 - w->r.y0;
        if ((w->flags & WF_ALPHA) && lx >= 0 && ly >= 0 && lx < w->surf.w && ly < w->surf.h &&
            (w->surf.px[(i64)ly * w->surf.pitch + lx] >> 24) == 0) {
            continue;
        }

        if (w->has_colorkey && lx >= 0 && ly >= 0 && lx < w->surf.w && ly < w->surf.h &&
            (w->surf.px[(i64)ly * w->surf.pitch + lx] & 0xFFFFFFu) == (w->colorkey & 0xFFFFFFu)) {
            continue;
        }

        *zone = Z_CLIENT;

        if (!(w->flags & WF_DECOR)) {
            if (sizable) {
                /* Keep custom-frame inner grab thin (3 px top, 4 px sides/bottom) so
                   tabs and custom window buttons near the top edge are never stolen. */
                int edges = 0;

                if (lx < 4) {
                    edges |= 1;
                }

                if (lx >= W - 4) {
                    edges |= 2;
                }

                if (ly < 3) {
                    edges |= 4;
                }

                if (ly >= H - 4) {
                    edges |= 8;
                }

                if (edges) {
                    *zone = Z_RESIZE | edges;
                }
            }

            return w;
        }

        if (ly >= 0 && ly < WM_TITLE_H) {
            static const int zones[3] = {Z_CLOSE, Z_MAX, Z_MIN};
            *zone = Z_TITLE;
            for (int b = 0; b < 3; b++) {
                i32 bx = lx - (button_x(w, zones[b]) - BUTTON_W / 2);

                if (zones[b] == Z_MAX && !(w->flags & WF_RESIZE)) {
                    continue;
                }

                if (bx >= 0 && bx < BUTTON_W) {
                    *zone = zones[b];
                    return w;
                }
            }
        }

        if (sizable) {
            int edges = 0, near_x = lx < CORNER_GRAB || lx >= W - CORNER_GRAB,
                near_y = ly < CORNER_GRAB || ly >= H - CORNER_GRAB;

            if (lx < GRAB || (near_y && lx < CORNER_GRAB && (ly < GRAB || ly >= H - GRAB))) {
                edges |= 1;
            }

            if (lx >= W - GRAB ||
                (near_y && lx >= W - CORNER_GRAB && (ly < GRAB || ly >= H - GRAB))) {
                edges |= 2;
            }

            if (ly < GRAB || (near_x && ly < CORNER_GRAB && (lx < GRAB || lx >= W - GRAB))) {
                edges |= 4;
            }

            if (ly >= H - GRAB ||
                (near_x && ly >= H - CORNER_GRAB && (lx < GRAB || lx >= W - GRAB))) {
                edges |= 8;
            }

            if (edges) {
                *zone = Z_RESIZE | edges;
            }
        }

        return w;
    }
    *zone = Z_NONE;
    return NULL;
}

static int shape_for(int zone)
{
    if (!(zone & Z_RESIZE)) {
        return CUR_ARROW;
    }

    int e = zone & 15;
    if (e == 5 || e == 10) {
        return CUR_NWSE; /* top-left, bottom-right */
    }

    if (e == 6 || e == 9) {
        return CUR_NESW;
    }

    return (e & 3) ? CUR_EW : CUR_NS;
}

static void drag_update(void)
{
    Window *w = s_drag_win;
    i32 dx = s_mx - s_drag_mx, dy = s_my - s_drag_my;
    Rect r = s_drag_start;

    if (s_drag == DRAG_MOVE) {
        r = rect_move(r, dx, dy);
        /* Keep the title bar reachable above the bottom panel. */
        i32 sx = 0, sy = 0;

        if (r.y0 < 0) {
            sy = -r.y0;
        }

        if (r.y0 > g_scr_h - PANEL_H - WM_TITLE_H) {
            sy = g_scr_h - PANEL_H - WM_TITLE_H - r.y0;
        }

        if (r.x1 < 80) {
            sx = 80 - r.x1;
        }

        if (r.x0 > g_scr_w - 80) {
            sx = g_scr_w - 80 - r.x0;
        }

        wm_move(w, r.x0 + sx, r.y0 + sy);
        return;
    }

    i32 minw = w->min_w + ((w->flags & WF_DECOR) ? 2 * WM_BORDER : 0);
    i32 minh = w->min_h + ((w->flags & WF_DECOR) ? WM_TITLE_H + WM_BORDER : 0);

    if (s_drag_edges & 1) {
        r.x0 = r.x0 + dx > r.x1 - minw ? r.x1 - minw : r.x0 + dx;
        if ((i64)r.x1 - (i64)r.x0 > MAX_SCR_W) {
            r.x0 = r.x1 - MAX_SCR_W;
        }
    }

    if (s_drag_edges & 2) {
        r.x1 = r.x1 + dx < r.x0 + minw ? r.x0 + minw : r.x1 + dx;
        if ((i64)r.x1 - (i64)r.x0 > MAX_SCR_W) {
            r.x1 = r.x0 + MAX_SCR_W;
        }
    }

    if (s_drag_edges & 4) {
        r.y0 = r.y0 + dy > r.y1 - minh ? r.y1 - minh : r.y0 + dy;
        if (r.y0 < 0) {
            r.y0 = 0;
        }

        if ((i64)r.y1 - (i64)r.y0 > MAX_SCR_W) {
            r.y0 = r.y1 - MAX_SCR_W;
        }
    }

    if (s_drag_edges & 8) {
        r.y1 = r.y1 + dy < r.y0 + minh ? r.y0 + minh : r.y1 + dy;
        if (r.y1 > g_scr_h - PANEL_H) {
            r.y1 = g_scr_h - PANEL_H;
        }

        if ((i64)r.y1 - (i64)r.y0 > MAX_SCR_W) {
            r.y1 = r.y0 + MAX_SCR_W;
        }
    }

    w->pending = r; /* applied once per frame, not per mouse packet */
    w->has_pending = 1;
    wm_request_frame();
}

static void mouse_event(Window *w, int type, int button, int wheel, u8 injected)
{
    Rect c = wm_client_rect(w);
    WmEvent e = {type, s_mx - c.x0, s_my - c.y0};
    e.button = type == WE_MOUSE_WHEEL ? wheel : button;
    e.buttons = s_btn;

    if (g_keydown[VK_SHIFT]) {
        e.mods |= MOD_SHIFT;
    }

    if (g_keydown[VK_CONTROL]) {
        e.mods |= MOD_CTRL;
    }

    e.injected = injected;
    send(w, &e);
}

static void on_mouse(const InputEvent *in)
{
    u32 old = s_btn;
    i32 ox = s_mx, oy = s_my;
    u8 inj = in->injected ? 1 : 0;
    s_mx += in->dx;
    s_my += in->dy;
    s_raw_dx += in->dx;
    s_raw_dy += in->dy;
    s_raw_dz += (i64)in->wheel * WHEEL_DELTA;
    clamp_cursor();
    s_btn = in->buttons;
    g_keydown[VK_LBUTTON] = s_btn & 1;
    g_keydown[VK_RBUTTON] = (s_btn >> 1) & 1;
    g_keydown[VK_MBUTTON] = (s_btn >> 2) & 1;
    u32 pressed = s_btn & ~old, released = old & ~s_btn;

    if (inj) {
        s_last_injected_input_us = time_us();
    } else if (pressed || released) {
        s_last_local_input_us = time_us();
    }

    u32 rel_inj = s_btn_injected & released;

    if (pressed) {
        if (inj) {
            s_btn_injected |= pressed;
        } else {
            s_btn_injected &= ~pressed;
        }
    }

    s_btn_injected &= ~released;
    for (int b = 0; b < 3; b++) { /* VK_LBUTTON, VK_RBUTTON, VK_MBUTTON */
        if ((pressed | released) >> b & 1) {
            wm_input_key((u8)(b == 2 ? VK_MBUTTON : b + 1), s_btn >> b & 1);
        }
    }
    int moved = s_mx != ox || s_my != oy;

    if ((in->dx || in->dy || pressed || released || in->wheel) && s_focus && !s_drag) {
        u32 bf = 0;

        if (pressed & 1u) {
            bf |= RI_MOUSE_LEFT_BUTTON_DOWN;
        }

        if (released & 1u) {
            bf |= RI_MOUSE_LEFT_BUTTON_UP;
        }

        if (pressed & 2u) {
            bf |= RI_MOUSE_RIGHT_BUTTON_DOWN;
        }

        if (released & 2u) {
            bf |= RI_MOUSE_RIGHT_BUTTON_UP;
        }

        if (pressed & 4u) {
            bf |= RI_MOUSE_MIDDLE_BUTTON_DOWN;
        }

        if (released & 4u) {
            bf |= RI_MOUSE_MIDDLE_BUTTON_UP;
        }

        if (in->wheel) {
            bf |= RI_MOUSE_WHEEL;
        }

        WmEvent re = {WE_RAW_MOUSE};
        re.x = in->dx;
        re.y = in->dy;
        re.buttons = bf;
        re.button = in->wheel ? in->wheel * WHEEL_DELTA : 0;
        re.injected = (inj || rel_inj) ? 1 : 0;
        send(s_focus, &re);
    }

    if (s_drag) {
        if (!(s_btn & 1)) {
            s_drag = DRAG_NONE;
        } else if (moved) {
            drag_update();
        }

        return;
    }

    if (s_app_capture && !shown(s_app_capture)) {
        drop_app_capture();
    }

    if (s_app_capture) {
        Window *cap = s_app_capture;

        if (pressed) {
            int hzone = Z_CLIENT;

            Window *hit = hit_test(s_mx, s_my, &hzone);
            if (hit && hit->owner == cap->owner) {
                s_capture = cap;
                for (int b = 0; b < 3; b++) {
                    if (pressed & (1u << b)) {
                        mouse_event(cap, WE_MOUSE_DOWN, b, 0, inj);
                    }
                }
                return;
            }

            drop_app_capture();
        } else if (released) {
            if (s_capture == cap && !s_btn) {
                s_capture = NULL;
            }

            for (int b = 0; b < 3; b++) {
                if (released & (1u << b)) {
                    mouse_event(cap, WE_MOUSE_UP, b, 0, (inj || ((rel_inj >> b) & 1u)) ? 1 : 0);
                }
            }
            return;
        } else {
            if (moved) {
                mouse_event(cap, WE_MOUSE_MOVE, 0, 0, inj);
            }

            if (in->wheel) {
                mouse_event(cap, WE_MOUSE_WHEEL, 0, in->wheel, inj);
            }

            return;
        }
    }

    int zone = Z_CLIENT;

    Window *t = s_capture;
    if (!t) {
        t = hit_test(s_mx, s_my, &zone);
    }

    s_shape = shape_for(zone);

    Window *hover = zone == Z_CLIENT ? t : NULL;
    if (hover != s_hover) {
        if (s_hover) {
            mouse_event(s_hover, WE_MOUSE_LEAVE, 0, 0, inj);
        }

        s_hover = hover;
    }

    Window *bhwin = (zone == Z_CLOSE || zone == Z_MAX || zone == Z_MIN) ? t : NULL;

    int bhzone = bhwin ? zone : Z_NONE;
    if (bhwin != s_btn_hover_win || bhzone != s_btn_hover_zone) {
        Window *old_bh = s_btn_hover_win;
        s_btn_hover_win = bhwin;
        s_btn_hover_zone = bhzone;
        redecorate(old_bh);

        if (bhwin && bhwin != old_bh) {
            redecorate(bhwin);
        }
    }

    if (pressed) {
        if (!t) {
            set_focus(NULL); /* a click on the desktop: menus close */
        } else {
            if (t != s_focus) {
                if (t->flags & WF_NOFOCUS) {
                    raise(t);
                } else {
                    wm_focus(t);
                }
            } else {
                raise(t);
            }

            if (!t->used) {
                return;
            }

            if (zone == Z_CLIENT) {
                s_capture = t;
                for (int b = 0; b < 3; b++) {
                    if (pressed & (1u << b)) {
                        mouse_event(t, WE_MOUSE_DOWN, b, 0, inj);
                    }
                }
            } else if (pressed & 1) {
                if (zone == Z_TITLE) {
                    if (s_click_win == t && g_ticks - s_click_tick < HZ * 2 / 5) {
                        s_click_win = NULL;
                        wm_toggle_max(t);
                    } else {
                        s_click_win = t;
                        s_click_tick = g_ticks;

                        if (!t->maximized) {
                            s_drag = DRAG_MOVE;
                        }
                    }
                } else if (zone & Z_RESIZE) {
                    s_drag = DRAG_RESIZE;
                    s_drag_edges = zone & 15;
                } else {
                    s_press_win = t;
                    s_press_zone = zone;
                    redecorate(t);
                }

                if (s_drag) {
                    drop_app_capture();
                    WmEvent ce = {WE_CANCEL_MODE};
                    send(t, &ce);
                    s_drag_win = t;
                    s_drag_mx = s_mx;
                    s_drag_my = s_my;
                    s_drag_start = t->r;
                }
            }
        }

        return;
    }

    if (released) {
        if (s_capture) {
            Window *c = s_capture;

            if (!s_btn) {
                s_capture = NULL;
            }

            for (int b = 0; b < 3; b++) {
                if (released & (1u << b)) {
                    mouse_event(c, WE_MOUSE_UP, b, 0, (inj || ((rel_inj >> b) & 1u)) ? 1 : 0);
                }
            }
        } else if (s_press_win && (released & 1)) {
            Window *w = s_press_win;
            s_press_win = NULL;
            redecorate(w);

            if (t == w && zone == s_press_zone) {
                WmEvent e = {WE_CLOSE};
                e.injected = (inj || (rel_inj & 1u)) ? 1 : 0;

                if (zone == Z_CLOSE) {
                    send(w, &e);
                } else if (zone == Z_MAX) {
                    wm_toggle_max(w);
                } else if (zone == Z_MIN) {
                    wm_minimize(w);
                }
            }
        }

        return;
    }

    if (moved && t && zone == Z_CLIENT) {
        mouse_event(t, WE_MOUSE_MOVE, 0, 0, inj);
    }

    if (in->wheel && t && zone == Z_CLIENT) {
        mouse_event(t, WE_MOUSE_WHEEL, 0, in->wheel, inj);
    }
}

/* ------------------------------------------------------------- keyboard */

static void on_key(const InputEvent *in)
{
    u8 inj = in->injected ? 1 : 0;
    if (inj) {
        s_last_injected_input_us = time_us();
    } else if (in->down) {
        s_last_local_input_us = time_us();
    }

    if (in->down) {
        s_win_alone = in->vk == 0x5B;
        s_win_alone_injected = (in->vk == 0x5B) ? inj : 0;

        if ((in->mods & MOD_ALT) && in->vk == 0x09) { /* Alt+Tab: bring up the bottom window */
            for (int i = 0; i < s_nz; i++) {
                if (s_z[i]->visible && !(s_z[i]->flags & (WF_NOFOCUS | WF_POPUP | WF_NOLIST))) {
                    wm_focus(s_z[i]);
                    break;
                }
            }
            return;
        }

        if ((in->mods & MOD_ALT) && in->vk == 0x73) { /* Alt+F4 */
            if (g_installer_mode) {
                return;
            }

            WmEvent e = {WE_CLOSE};
            e.injected = inj;
            send(s_focus, &e);
            return;
        }

        if ((in->mods & MOD_WIN) && in->vk == 0x0D) { /* Super+Enter */
            if (!g_installer_mode) {
                desktop_open_terminal();
            }

            return;
        }

        if ((in->mods & MOD_WIN) && in->vk == 0x20) { /* Super+Space: Command Palette */
            if (!g_installer_mode) {
                desktop_toggle_palette();
            }

            return;
        }

        if (in->vk == 0x2C || ((in->mods & MOD_WIN) && (in->mods & MOD_SHIFT) && in->vk == 'S')) {
            if (!g_installer_mode) {
                desktop_screenshot();
            }

            return;
        }

        if (((in->mods & MOD_ALT) && in->vk == 0x78) || /* Alt+F9 */
            ((in->mods & MOD_WIN) && (in->mods & MOD_SHIFT) && in->vk == 'R')) {
            if (!g_installer_mode) {
                desktop_toggle_record(1);
            }

            return;
        }
    } else if (in->vk == 0x5B && s_win_alone) { /* Super alone: the menu */
        u8 menu_inj = (inj || s_win_alone_injected) ? 1 : 0;
        s_win_alone = 0;
        s_win_alone_injected = 0;

        if (!g_installer_mode) {
            desktop_toggle_menu_ex(menu_inj);
        }

        return;
    }

    if (in->vk == 0x5B) {
        return;
    }

    WmEvent e = {WE_KEY};
    e.vk = in->vk;
    e.ch = in->ch;
    e.down = in->down;
    e.mods = in->mods;
    e.injected = inj;
    send(s_focus, &e);
}

void wm_post_input(const InputEvent *e)
{
    /* Fold mouse motion into a queued packet with the same buttons. */
    if (e->type == EV_MOUSE && s_evh != s_evt) {
        InputEvent *l = &s_evq[(s_evh - 1) % EVQ];
        if (l->type == EV_MOUSE && l->buttons == e->buttons && !l->wheel && !e->wheel) {
            l->dx += e->dx;
            l->dy += e->dy;
            l->injected |= e->injected;
            return;
        }
    }

    if (s_evh - s_evt < EVQ) {
        s_evq[s_evh++ % EVQ] = *e;
    }

    sched_wake(&s_chan);
}

/* --------------------------------------------------------------- frames */

/* The window whose surface holds every pixel of band b as paint() would
   compose it: b lies inside the opaque core of the topmost window that
   touches it. NULL if there is none. */
static const Window *direct_source(Rect b)
{
    for (int k = s_nz - 1; k >= 0; k--) {
        const Window *w = s_z[k];
        if (!shown(w) || rect_empty(rect_and(extent(w), b))) {
            continue;
        }

        return contains(opaque_core(w), b) ? w : NULL;
    }
    return NULL;
}

/* Compose and present the dirty rectangle r in bands. Between two bands
   the BKL is released, so other CPUs enter the kernel; a band composed in
   the back buffer is presented without the BKL. That copy reads the band
   of s_back, s_cursor and the local cur, and writes s_line and the
   framebuffer. While it runs, no other CPU writes any of them: s_back is
   written only by paint() under the BKL, by this thread or by
   back_repair() of wm_backbuffer(), which paints only stale rectangles,
   and back_fresh() has just taken this band out of the stale list;
   s_cursor is written once at boot; s_line and the framebuffer are
   written only by this thread (the console draws to the framebuffer only
   before the desktop starts and after a panic, which stops this CPU). A
   band copied from a window surface keeps the BKL, because the window's
   owner may draw into or free that surface at any time. */
static void compose(Rect r, const Cur *cur)
{
    r = rect_and(r, rect(0, 0, g_scr_w, g_scr_h));
    if (rect_empty(r)) {
        return;
    }

    i32 rows = BAND_PX / (r.x1 - r.x0);
    if (rows < 1) {
        rows = 1;
    }

    for (i32 y = r.y0; y < r.y1; y += rows) {
        Rect b = rect_and(rect(r.x0, y, r.x1, y + rows < r.y1 ? y + rows : r.y1),
                          rect(0, 0, g_scr_w, g_scr_h));
        if (rect_empty(b)) {
            continue;
        }

        i32 ox = s_fb_ox, oy = s_fb_oy;
        if (ox < 0 || oy < 0 || ox >= s_fb.w || oy >= s_fb.h) {
            continue;
        }

        b = rect_and(b, rect(0, 0, s_fb.w - ox, s_fb.h - oy));
        if (rect_empty(b)) {
            continue;
        }

        const Window *w = direct_source(b);
        if (w && stale_add(b)) {
            present(b, &w->surf, b.x0 - w->r.x0, b.y0 - w->r.y0, cur, ox, oy);
            s_direct_rows += (u64)(b.y1 - b.y0);
            bkl_unlock();
        } else {
            paint(b, s_nz - 1);
            back_fresh(b);
            Surface back_snap = s_back;
            bkl_unlock();
            present(b, &back_snap, b.x0, b.y0, cur, ox, oy);
        }

        bkl_lock();
    }
}

static void frame(void)
{
    u64 t0 = time_us();
    for (int i = 0; i < MAX_WIN; i++) {
        if (s_win[i].used && s_win[i].has_pending) {
            s_win[i].has_pending = 0;
            apply_rect(&s_win[i], s_win[i].pending);
        }
    }
    desktop_frame();
    Rect list[MAX_DIRTY];
    int n = s_ndirty;
    memcpy(list, s_dirty, sizeof list);
    s_ndirty = 0;
    s_need_frame = 0;
    Cur cur = cursor_now();
    for (int i = 0; i < n; i++) {
        compose(list[i], &cur);
    }

    /* The cursor may have changed while the BKL was free: the bands show
       it as cur, the rest of the screen as s_cur_drawn. */
    Cur now = cursor_now();
    if (!cur_same(&cur, &now)) {
        present_back(cur.r, &now);
        present_back(now.r, &now);
    }

    cursor_update();

    if (n) {
        s_us_last = time_us() - t0;
        s_us_total += s_us_last;

        if (s_us_last > s_us_max) {
            s_us_max = s_us_last;
        }

        s_frames++;
        s_perf_frames++;
        s_perf_us += s_us_last;

        if (s_us_last > s_perf_max) {
            s_perf_max = s_us_last;
        }
    }
}

#include "wm_gpu.inl"

static void wm_load_saved_display_cfg(void)
{
    if (s_disp_cfg_loaded || !fs_mounted()) {
        return;
    }

    s_disp_cfg_loaded = 1;
    static char buf[256];

    FsFile *f = NULL;
    if (fs_open("\\PetraOS\\config\\display.cfg", 0, &f) != 0 || !f) {
        return;
    }

    i64 n = fs_read(f, 0, buf, sizeof(buf) - 1);
    fs_close(f);

    if (n <= 0) {
        return;
    }

    buf[n] = 0;
    u32 w = 0, h = 0, hz = 0;
    const char *p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }

        if (kstrnicmp(p, "width=", 6) == 0) {
            p += 6;
            while (*p >= '0' && *p <= '9') {
                w = w * 10u + (u32)(*p - '0');
                p++;
            }
        } else if (kstrnicmp(p, "height=", 7) == 0) {
            p += 7;
            while (*p >= '0' && *p <= '9') {
                h = h * 10u + (u32)(*p - '0');
                p++;
            }
        } else if (kstrnicmp(p, "hz=", 3) == 0) {
            p += 3;
            while (*p >= '0' && *p <= '9') {
                hz = hz * 10u + (u32)(*p - '0');
                p++;
            }
        }

        while (*p && *p != '\n') {
            p++;
        }
    }
    /* RULES 3.2: GPU display-clock / refresh-rate changes MUST NOT happen during
       boot or driver initialization. Restore saved logical viewport size only. */
    (void)hz;

    if (w && h && (w != (u32)g_scr_w || h != (u32)g_scr_h)) {
        wm_set_display_mode(w, h, 0u);
    }
}

void wm_query_display(void *out_abi)
{
    PetraDisplayStateAbi *st = (PetraDisplayStateAbi *)out_abi;
    if (!st) {
        return;
    }

    memset(st, 0, sizeof *st);
    const GpuDisplayOps *disp = gpudev_display();
    int is_nv = gpudev_display_is_nv();
    st->version = 1u;
    st->cur_w = (u32)g_scr_w;
    st->cur_h = (u32)g_scr_h;
    st->cur_hz = disp->hz();
    st->gpu_active = (s_gpu_mode || is_nv) ? 1u : 0u;
    disp->get_info(st->monitor, sizeof st->monitor, st->link_info, sizeof st->link_info,
                   &st->native_w, &st->native_h, &st->native_hz);

    if (!st->native_w) {
        st->native_w = (u32)g_boot.fb_width;
    }

    if (!st->native_h) {
        st->native_h = (u32)g_boot.fb_height;
    }

    if (!st->native_hz) {
        st->native_hz = 60u;
    }

    /* Build resolution list: on NVIDIA, keep the GOP boot mode as an explicit
       entry when it differs from the EDID preferred mode (e.g. TV EDID).
       On AMD, keep the exact native-first filtering without mixing pairs. */
    static const u32 k_res[][2] = {
        {3840, 2160}, {3440, 1440}, {2560, 1440}, {2560, 1080}, {1920, 1200},
        {1920, 1080}, {1680, 1050}, {1600, 900},  {1440, 900},  {1280, 800},
        {1280, 720},  {1024, 768},  {800, 600},
    };
    u32 nr = 0;
    u32 max_w = st->native_w;
    u32 max_h = st->native_h;

    if (is_nv) {
        u32 bw = (u32)g_boot.fb_width;
        u32 bh = (u32)g_boot.fb_height;

        if (bw > max_w) {
            max_w = bw;
        }

        if (bh > max_h) {
            max_h = bh;
        }

        if (bw && bh && (bw != st->native_w || bh != st->native_h)) {
            st->res[nr].width = bw;
            st->res[nr].height = bh;
            nr++;
        }
    }

    st->res[nr].width = st->native_w;
    st->res[nr].height = st->native_h;
    nr++;
    for (usize i = 0; i < sizeof(k_res) / sizeof(k_res[0]) && nr < PETRA_DISP_MAX_RES; i++) {
        u32 rw = k_res[i][0], rh = k_res[i][1];
        if (rw > max_w || rh > max_h) {
            continue;
        }

        int dup = 0;
        for (u32 j = 0; j < nr; j++) {
            if (st->res[j].width == rw && st->res[j].height == rh) {
                dup = 1;
                break;
            }
        }

        if (dup) {
            continue;
        }

        st->res[nr].width = rw;
        st->res[nr].height = rh;
        nr++;
    }
    st->nres = nr;

    u32 rates[PETRA_DISP_MAX_RATES];

    int nrates = disp->get_rates(rates, PETRA_DISP_MAX_RATES);
    if (nrates < 1) {
        rates[0] = st->cur_hz;
        nrates = 1;
    }

    st->nrates = (u32)nrates;
    for (int i = 0; i < nrates; i++) {
        st->rates[i] = rates[i];
    }
}

static int wm_apply_display_mode_inner(u32 w, u32 h, u32 hz, int from_user, Process *req_owner)
{
    u32 nat_w = (u32)g_boot.fb_width, nat_h = (u32)g_boot.fb_height;
    if (!nat_w || !nat_h) {
        return 0;
    }

    if (!w) {
        w = (u32)g_scr_w;
    }

    if (!h) {
        h = (u32)g_scr_h;
    }

    u32 cur_w = (u32)g_scr_w;
    u32 cur_h = (u32)g_scr_h;
    const GpuDisplayOps *disp = gpudev_display();
    u32 cur_hz = disp->hz();

    if (!hz) {
        hz = cur_hz;
    }

    w &= ~1u;
    h &= ~1u;

    if (w < 800u || h < 600u || w > nat_w || h > nat_h) {
        return 0;
    }

    /* 1. Switch hardware refresh rate first if requested on DCN 3.0 GPU backend.
          Also allow reverting modified DCN3 timing after a GPU fallback (FIXDISP-2). */
    if (!s_gpu_mode && hz != cur_hz) {
        u32 nat_hz = 60u;
        disp->get_info(NULL, 0, NULL, 0, NULL, NULL, &nat_hz);

        if (hz == nat_hz ||
            (s_disp_confirm_pending && s_disp_prev_hz != 0u && hz == s_disp_prev_hz)) {
            disp->revert_timing();
            s_disp_confirm_pending = 0;
            s_disp_confirm_deadline = 0;
            s_disp_confirm_owner = NULL;
            s_disp_switch_us = 0;
        }
    } else if (s_gpu_mode && hz != cur_hz) {
        u32 nat_hz = 60u;
        disp->get_info(NULL, 0, NULL, 0, NULL, NULL, &nat_hz);
        /* FIXDISP-4: exempt ONLY native baseline and an active pending-confirm fallback;
           arm the 15 s auto-revert for every non-native switch. */
        int is_native = (hz == nat_hz);
        int is_pending_revert =
            (s_disp_confirm_pending && s_disp_prev_hz != 0u && hz == s_disp_prev_hz);

        if (!disp->set_refresh(hz)) {
            return 0;
        }

        if (from_user && !is_native && !is_pending_revert) {
            if (!s_disp_confirm_pending) {
                s_disp_prev_w = cur_w;
                s_disp_prev_h = cur_h;
                s_disp_prev_hz = cur_hz;
            }

            s_disp_confirm_pending = 1;
            s_disp_confirm_owner = req_owner;
            s_disp_switch_us = time_us();
            s_disp_confirm_deadline = g_ticks + 15ull * HZ;
            kprintf("wm: armed 15s auto-revert for %u Hz (safe fallback %ux%u @ %u Hz)\n", hz,
                    s_disp_prev_w, s_disp_prev_h, s_disp_prev_hz);
            sched_wake(&s_chan);
        } else {
            s_disp_confirm_pending = 0;
            s_disp_confirm_deadline = 0;
            s_disp_confirm_owner = NULL;
            s_disp_switch_us = 0;
        }
    }

    /* 2. Switch logical & scanout resolution if dimensions changed. */
    if (w != (u32)g_scr_w || h != (u32)g_scr_h) {
        if (s_gpu_mode) {
            disp->wait_flip(100);
            disp->wait_comp(500);
        }

        g_scr_w = (i32)w;
        g_scr_h = (i32)h;
        s_back.w = (i32)w;
        s_back.h = (i32)h;
        s_has_clip = 0;
        s_nstale = 0;
        s_ndirty = 0;

        desktop_on_resize((i32)w, (i32)h);

        if (s_gpu_mode) {
            const Surface *wp = desktop_wallpaper();
            if (!disp->set_viewport(w, h, wp ? wp->px : NULL, wp ? (u32)wp->pitch : 0u)) {
                /* Roll back logical resolution, desktop layout, wallpaper, and schedule
                   a full repaint so a failed modeset never leaves a black/stale screen. */
                g_scr_w = (i32)cur_w;
                g_scr_h = (i32)cur_h;
                s_back.w = (i32)cur_w;
                s_back.h = (i32)cur_h;
                desktop_on_resize((i32)cur_w, (i32)cur_h);
                const Surface *old_wp = desktop_wallpaper();
                (void)disp->set_viewport(cur_w, cur_h, old_wp ? old_wp->px : NULL,
                                         old_wp ? (u32)old_wp->pitch : 0u);
                s_gpu_prev_dirty[0] = rect(0, 0, (i32)cur_w, (i32)cur_h);
                s_gpu_nprev = 1;
                add_dirty(rect(0, 0, (i32)cur_w, (i32)cur_h));
                disp->bump_geom_gen();
                s_need_frame = 1;
                sched_wake(&s_chan);
                return 0;
            }
        } else {
            /* Clear full native framebuffer to black so centered lower resolutions have clean
             * borders. */
            u64 fb_px = (u64)s_fb.pitch * (u64)nat_h;
            if (s_fb.px && fb_px) {
                memset(s_fb.px, 0, fb_px * 4ull);
            }

            s_fb_ox = ((i32)nat_w - (i32)w) / 2;
            s_fb_oy = ((i32)nat_h - (i32)h) / 2;
        }

        /* Re-fit maximized windows and clamp floating windows into the new work area. */
        for (int i = 0; i < MAX_WIN; i++) {
            Window *win = &s_win[i];
            if (!win->used || (win->flags & WF_NOLIST)) {
                continue;
            }

            if (win->maximized) {
                win->has_pending = 0;
                apply_rect(win, rect(0, 0, (i32)w, (i32)h - PANEL_H));
            } else {
                i32 ww = win->r.x1 - win->r.x0, wh = win->r.y1 - win->r.y0;

                i32 nx = win->r.x0, ny = win->r.y0;
                if (nx + 80 > (i32)w) {
                    nx = (i32)w - ww;
                }

                if (ny + WM_TITLE_H > (i32)h - PANEL_H) {
                    ny = (i32)h - PANEL_H - wh;
                }

                if (nx < 0) {
                    nx = 0;
                }

                if (ny < 0) {
                    ny = 0;
                }

                if (nx != win->r.x0 || ny != win->r.y0) {
                    wm_move(win, nx, ny);
                }
            }
        }

        clamp_cursor();
        s_cur_drawn.r = rect(0, 0, 0, 0);
        s_cur_prev_drawn.r = rect(0, 0, 0, 0);
        s_gpu_prev_dirty[0] = rect(0, 0, (i32)w, (i32)h);
        s_gpu_nprev = 1;
        add_dirty(rect(0, 0, (i32)w, (i32)h));
        disp->bump_geom_gen();
        s_need_frame = 1;
        sched_wake(&s_chan);
        win32_broadcast_display_change(w, h);
    } else {
        /* Refresh rate changed at same resolution: still notify Win32 apps! */
        win32_broadcast_display_change(w, h);
    }

    return 1;
}

static void wm_process_mode_req(void)
{
    if (s_mode_req.done_seq == s_mode_req.seq) {
        return;
    }

    u32 seq = s_mode_req.seq;
    u32 w = s_mode_req.w;
    u32 h = s_mode_req.h;
    u32 hz = s_mode_req.hz;
    int from_user = s_mode_req.from_user;
    Process *own = s_mode_req.owner;
    int rc = wm_apply_display_mode_inner(w, h, hz, from_user, own);
    s_mode_req.result = rc;
    s_mode_req.done_seq = seq;
    sched_wake(&s_mode_req_done_chan);
}

static void wm_check_disp_confirm(void)
{
    if (!s_disp_confirm_pending || g_ticks < s_disp_confirm_deadline) {
        return;
    }

    u32 rw = s_disp_prev_w ? s_disp_prev_w : (u32)g_scr_w;
    u32 rh = s_disp_prev_h ? s_disp_prev_h : (u32)g_scr_h;
    u32 rhz = s_disp_prev_hz;
    s_disp_confirm_pending = 0;
    s_disp_confirm_deadline = 0;
    s_disp_confirm_owner = NULL;
    s_disp_switch_us = 0;
    kprintf(
        "wm: display refresh rate confirmation timed out (15s); auto-reverting to %ux%u @ %u Hz\n",
        rw, rh, rhz);

    if (rhz && s_gpu_mode) {
        if (!wm_apply_display_mode_inner(rw, rh, rhz, 0, NULL)) {
            gpudev_display()->revert_timing();
        }
    } else {
        gpudev_display()->revert_timing();
    }
}

int wm_caller_has_hw_input(struct Process *p)
{
    if (!p || !s_focus || s_focus->owner != p) {
        return 0;
    }

    if (!g_thread || g_thread->in_hw_input == 0u || g_thread->last_hw_us == 0ull) {
        return 0;
    }

    u64 now = time_us();
    if (now - g_thread->last_hw_us > 5000000ull) {
        return 0;
    }

    if (g_thread->last_hw_us <= s_last_injected_input_us) {
        return 0;
    }

    if (dev_injected_within(5u * HZ)) {
        return 0;
    }

    return 1;
}

int wm_set_display_mode(u32 w, u32 h, u32 hz)
{
    int from_user = (g_proc != NULL) ? 1 : 0;

    /* FIXDISP-1 confirm handshake: disarm kernel 15s auto-revert without touching OTG.
       Applied regardless of Dev Mode: requires dev_allow_hw() OR the exact trusted
       process that requested the switch with fresh local non-injected input arriving
       AFTER s_disp_switch_us (so a process cannot self-confirm in back-to-back calls). */
    if (hz & WM_DISP_HZ_CONFIRM) {
        u32 req_hz = hz & ~WM_DISP_HZ_CONFIRM;

        if (!s_disp_confirm_pending) {
            return 1;
        }

        u32 live_hz = gpudev_display()->hz();
        if (from_user && (req_hz == 0u || req_hz != live_hz)) {
            return 0;
        }

        if (!from_user && req_hz != 0u && req_hz != live_hz) {
            return 0;
        }

        if (from_user && !dev_allow_hw()) {
            u64 now = time_us();
            int owner_ok =
                (proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY) && s_disp_confirm_owner == g_proc);
            int focused_caller = (s_focus != NULL && s_focus->owner == g_proc);

            /* DISP-2: require the call to run synchronously inside a real, non-injected
               hardware click/key event delivered to Settings' own window after the switch. */
            int hw_origin = (g_thread != NULL && g_thread->in_hw_input > 0u &&
                             g_thread->last_hw_us > s_disp_switch_us &&
                             now - g_thread->last_hw_us <= 5000000ull &&
                             g_thread->last_hw_us > s_last_injected_input_us);
            if (!owner_ok || !focused_caller || !hw_origin || dev_injected_within(5u * HZ)) {
                kprintf("wm: blocked display refresh confirm for %u Hz (pid %u %s, owner=%d "
                        "focus=%d hw=%d)\n",
                        live_hz, g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?", owner_ok,
                        focused_caller, hw_origin);
                return 0;
            }
        }

        s_disp_confirm_pending = 0;
        s_disp_confirm_deadline = 0;
        s_disp_confirm_owner = NULL;
        s_disp_switch_us = 0;
        kprintf("wm: display refresh rate %u Hz confirmed\n", live_hz);
        return 1;
    }

    u32 nat_w = (u32)g_boot.fb_width, nat_h = (u32)g_boot.fb_height;
    if (!nat_w || !nat_h) {
        return 0;
    }

    if (!w) {
        w = (u32)g_scr_w;
    }

    if (!h) {
        h = (u32)g_scr_h;
    }

    u32 cur_hz = gpudev_display()->hz();

    if (!hz) {
        hz = cur_hz;
    }

    w &= ~1u;
    h &= ~1u;

    if (w < 800u || h < 600u || w > nat_w || h > nat_h) {
        return 0;
    }

    /* FIXDISP-1 & FIXDISP-4: gate display mode/refresh changes from ring 3 regardless of Dev Mode.
       Only allow-listed display settings (TRUST_CAP_DISPLAY) may call PetraDisplaySetMode from
       ring 3 (even during a Dev Mode --allow-hw session). Reverting to UEFI baseline Hz or to the
       active pending-confirm fallback stays allowed for Settings without hw_origin (so 10s timer
       revert works); all other non-native Hz changes require focus + synchronous non-injected
       hardware input (unless dev_allow_hw() is enabled for remote testing of Settings itself). */
    if (from_user) {
        if (!proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY)) {
            kprintf("wm: blocked display mode change to %ux%u @ %u Hz (pid %u %s, untrusted)\n", w,
                    h, hz, g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?");
            return 0;
        }

        if (hz != cur_hz && !dev_allow_hw()) {
            u32 nat_hz = 60u;
            gpudev_display()->get_info(NULL, 0, NULL, 0, NULL, NULL, &nat_hz);

            int is_revert = (hz == nat_hz) || (s_disp_confirm_pending && s_disp_prev_hz != 0u &&
                                               hz == s_disp_prev_hz);
            if (!is_revert) {
                u64 now = time_us();
                int focused_caller = (s_focus != NULL && s_focus->owner == g_proc);

                /* DISP-1 / DISP-2: only allow-listed Settings running inside a real,
                   non-injected hardware input handler on its focused window may change Hz. */
                int hw_origin =
                    (g_thread != NULL && g_thread->in_hw_input > 0u &&
                     g_thread->last_hw_us != 0ull && now - g_thread->last_hw_us <= 5000000ull &&
                     g_thread->last_hw_us > s_last_injected_input_us);
                if (!focused_caller || !hw_origin || dev_injected_within(5u * HZ)) {
                    kprintf(
                        "wm: blocked display refresh change to %u Hz (pid %u %s, focus=%d hw=%d)\n",
                        hz, g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?", focused_caller,
                        hw_origin);
                    return 0;
                }
            }
        }
    }

    /* Execute directly on the WM thread; otherwise serialize onto wm_main so
       resolution changes never race compose()/present() in CPU-framebuffer mode. */
    if (!s_wm_thread || g_thread == s_wm_thread) {
        return wm_apply_display_mode_inner(w, h, hz, from_user, g_proc);
    }

    kmutex_lock(&s_mode_req_mtx);
    /* Wait for any previous timed-out request still executing on wm_main before posting a new one.
     */
    u64 t0 = time_us();
    while (s_mode_req.done_seq != s_mode_req.seq && time_us() - t0 < 10000000ull) {
        sched_sleep(&s_mode_req_done_chan, 1);
    }

    if (s_mode_req.done_seq != s_mode_req.seq) {
        kmutex_unlock(&s_mode_req_mtx);
        return 0;
    }

    u32 my_seq = s_mode_req.seq + 1u;
    s_mode_req.w = w;
    s_mode_req.h = h;
    s_mode_req.hz = hz;
    s_mode_req.from_user = from_user;
    s_mode_req.owner = g_proc;
    s_mode_req.result = 0;
    s_mode_req.seq = my_seq;
    sched_wake(&s_chan);

    t0 = time_us();
    while (s_mode_req.done_seq != my_seq && time_us() - t0 < 10000000ull) {
        sched_sleep(&s_mode_req_done_chan, 1);
    }
    /* Never clear seq/done_seq on timeout; wm_main owns done_seq. */
    int rc = (s_mode_req.done_seq == my_seq) ? s_mode_req.result : 0;
    kmutex_unlock(&s_mode_req_mtx);
    return rc;
}

static void wm_main(void *arg)
{
    (void)arg;
    s_wm_thread = g_thread;
    for (;;) {
        g_wm_heartbeat++;
        wm_gpu_apply_req();
        wm_process_mode_req();
        wm_check_disp_confirm();
        while (s_evt != s_evh) {
            InputEvent e = s_evq[s_evt++ % EVQ];
            if (e.type == EV_KEY) {
                on_key(&e);
            } else {
                on_mouse(&e);
            }
        }

        if (g_ticks >= desktop_next_wake()) {
            s_need_frame = 1;
        }

        if (s_gpu_mode) {
            if (!s_disp_cfg_loaded && fs_mounted()) {
                wm_load_saved_display_cfg();
            }

            Cur cur = cursor_now();
            if (s_need_frame || s_gpu_recheck || !cur_same(&cur, &s_cur_drawn)) {
                s_gpu_recheck = 0;
                frame_gpu();
            }

            if (s_evt != s_evh || s_need_frame || s_gpu_req ||
                s_mode_req.done_seq != s_mode_req.seq) {
                continue;
            }

            u64 at = g_ticks, until = desktop_next_wake();

            if (s_disp_confirm_pending && s_disp_confirm_deadline < until) {
                until = s_disp_confirm_deadline;
            }

            u64 t = s_gpu_recheck ? 1 : (until > at ? until - at : 1);
            sched_block(&s_chan, t ? t : 1);
            continue;
        }

        u64 now = time_us();
        wm_gpu_poll_deferred_frees();

        /* A wake-up comes at a timer tick: a frame due within half a tick is composed now. */
        if (s_need_frame && now + TICK_US / 2 >= s_next_frame) {
            frame();

            /* After the initial GOP frame is visible and C: is mounted, activate GPU display if
             * present. */
            if (!s_gpu_tried && !s_gpu_user_off && fs_mounted()) {
                wm_gpu_try_init();
                wm_load_saved_display_cfg();
            }

            /* Frames that follow each other keep the FRAME_US rhythm; after a pause it restarts
             * now. */
            s_next_frame = now < s_next_frame + FRAME_US ? s_next_frame + FRAME_US : now + FRAME_US;
        } else {
            cursor_update();

            if (!s_gpu_tried && !s_gpu_user_off && fs_mounted()) {
                wm_gpu_try_init();
                wm_load_saved_display_cfg();
            }
        }

        if (s_evt != s_evh || s_gpu_req || s_mode_req.done_seq != s_mode_req.seq) {
            continue;
        }

        /* Sleep until the pending frame is due, or until the panel needs
           the clock. Either is in the future here (otherwise it was handled
           above); g_ticks stands still while kernel code runs, so never
           spin on it. */
        u64 t, at = g_ticks, until = desktop_next_wake();

        if (s_disp_confirm_pending && s_disp_confirm_deadline < until) {
            until = s_disp_confirm_deadline;
        }

        if (s_need_frame) {
            now = time_us();
            t = s_next_frame > now ? (s_next_frame - now + TICK_US - 1) / TICK_US : 1;
        } else {
            t = until > at ? until - at : 1;
        }

        sched_block(&s_chan, t ? t : 1);
    }
}

void wm_gpu_cmd(const char *arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) {
        arg++;
    }

    if (kstricmp(arg, "gpu on") == 0 || kstricmp(arg, "on") == 0) {
        s_gpu_req = 1;
        sched_wake(&s_chan);
        u64 t0 = time_us();
        while (s_gpu_req != 0 && time_us() - t0 < 5000000ull) {
            sched_sleep(&s_chan, 1);
        }
        kprintf("  wm: GPU display %s\n",
                s_gpu_mode ? "enabled" : "unavailable (using CPU framebuffer)");
    } else if (kstricmp(arg, "gpu off") == 0 || kstricmp(arg, "off") == 0) {
        s_gpu_req = -1;
        sched_wake(&s_chan);
        u64 t0 = time_us();
        while (s_gpu_req != 0 && time_us() - t0 < 2000000ull) {
            sched_sleep(&s_chan, 1);
        }
        kprintf("  wm: switched to CPU framebuffer\n");
    } else if (kstricmp(arg, "gpu") == 0 || kstricmp(arg, "gpu status") == 0 ||
               kstricmp(arg, "status") == 0) {
        char st[160];
        gpudev_display()->status(st, sizeof st);
        kprintf("  wm backend: %s\n", st);
    } else {
        kprintf("  usage: wm [gpu [on|off|status]]\n");
    }
}

/* Called with the BKL held by any thread; see compose() for why its
   repair cannot touch a band the window manager is presenting. */
const Surface *wm_backbuffer(void)
{
    if (s_gpu_mode) {
        if (!gpudev_display()->readback_front(s_back.px)) {
            return NULL;
        }

        return &s_back;
    }

    back_repair(rect(0, 0, g_scr_w, g_scr_h));
    return &s_back;
}

void wm_gpu_notify_ready(void)
{
    if (!s_gpu_mode && !s_gpu_user_off) {
        s_gpu_tried = 0;
        sched_wake(&s_chan);
    }
}

void wm_capture_release(void) { (void)amdgpu_disp_capture_release(); }

int wm_capture_release_sync(void) { return amdgpu_disp_capture_release(); }

int wm_capture_i420(u8 *dst_contig, u32 max_bytes, u32 scale_shift, u32 *out_w, u32 *out_h,
                    int *out_gpu)
{
    if (!dst_contig) {
        return 0;
    }

    if (scale_shift > 1u) {
        scale_shift = 1u;
    }

    if (s_gpu_mode) {
        int rc = amdgpu_disp_capture_i420(dst_contig, max_bytes, scale_shift, out_w, out_h);
        if (rc > 0) {
            if (out_gpu) {
                *out_gpu = 1;
            }

            return 1;
        }

        /* RECK-2: if GPU capture failed because capture was released/stopped or
           fence timed out (rc < 0), do NOT fall through into CPU fallback! */
        if (rc < 0) {
            return 0;
        }
    }

    /* CPU framebuffer fallback (used in QEMU, or NVIDIA GPU compositor readback). */
    if (s_gpu_mode) {
        if (!gpudev_display()->readback_front(s_back.px)) {
            return 0;
        }
    } else {
        back_repair(rect(0, 0, g_scr_w, g_scr_h));
    }

    if (!s_back.px || g_scr_w < 16 || g_scr_h < 16) {
        return 0;
    }

    u32 ow = ((u32)g_scr_w >> scale_shift) & ~7u;

    u32 oh = ((u32)g_scr_h >> scale_shift) & ~1u;
    if (ow < 16u || oh < 16u) {
        return 0;
    }

    u64 y_bytes = (u64)ow * (u64)oh;

    u64 uv_bytes = (u64)(ow >> 1) * (u64)(oh >> 1);
    if (y_bytes + 2ull * uv_bytes > (u64)max_bytes) {
        return 0;
    }

    u8 *yp = dst_contig;
    u8 *up = dst_contig + y_bytes;
    u8 *vp = up + uv_bytes;
    u32 pitch = (u32)s_back.pitch;
    const u32 *src = s_back.px;

    for (u32 y = 0; y < oh; y++) {
        const u32 *row0 = src + (u64)(y << scale_shift) * pitch;
        const u32 *row1 = scale_shift ? (row0 + pitch) : row0;
        u8 *dy = yp + (u64)y * ow;

        if (!scale_shift) {
            for (u32 x = 0; x < ow; x++) {
                u32 p = row0[x];
                u32 b = p & 0xFFu, g = (p >> 8) & 0xFFu, r = (p >> 16) & 0xFFu;
                dy[x] = (u8)(((66u * r + 129u * g + 25u * b + 128u) >> 8) + 16u);
            }
        } else {
            for (u32 x = 0; x < ow; x++) {
                u32 sx = x << 1;
                u32 p0 = row0[sx], p1 = row0[sx + 1], p2 = row1[sx], p3 = row1[sx + 1];
                u32 b = ((p0 & 0xFFu) + (p1 & 0xFFu) + (p2 & 0xFFu) + (p3 & 0xFFu) + 2u) >> 2;
                u32 g = (((p0 >> 8) & 0xFFu) + ((p1 >> 8) & 0xFFu) + ((p2 >> 8) & 0xFFu) +
                         ((p3 >> 8) & 0xFFu) + 2u) >>
                        2;
                u32 r = (((p0 >> 16) & 0xFFu) + ((p1 >> 16) & 0xFFu) + ((p2 >> 16) & 0xFFu) +
                         ((p3 >> 16) & 0xFFu) + 2u) >>
                        2;
                dy[x] = (u8)(((66u * r + 129u * g + 25u * b + 128u) >> 8) + 16u);
            }
        }
    }
    u32 hw = ow >> 1, hh = oh >> 1;
    u32 uv_row_step = 1u << scale_shift;
    for (u32 cy = 0; cy < hh; cy++) {
        const u32 *row0 = src + (u64)(cy << (1u + scale_shift)) * pitch;
        const u32 *row1 = row0 + (u64)uv_row_step * pitch;
        u8 *du = up + (u64)cy * hw;
        u8 *dv = vp + (u64)cy * hw;
        for (u32 cx = 0; cx < hw; cx++) {
            u32 sx = cx << (1u + scale_shift);
            u32 p0 = row0[sx], p1 = row0[sx + 1], p2 = row1[sx], p3 = row1[sx + 1];
            u32 b = ((p0 & 0xFFu) + (p1 & 0xFFu) + (p2 & 0xFFu) + (p3 & 0xFFu) + 2u) >> 2;
            u32 g = (((p0 >> 8) & 0xFFu) + ((p1 >> 8) & 0xFFu) + ((p2 >> 8) & 0xFFu) +
                     ((p3 >> 8) & 0xFFu) + 2u) >>
                    2;
            u32 r = (((p0 >> 16) & 0xFFu) + ((p1 >> 16) & 0xFFu) + ((p2 >> 16) & 0xFFu) +
                     ((p3 >> 16) & 0xFFu) + 2u) >>
                    2;
            du[cx] = (u8)((32896u + 112u * b - 38u * r - 74u * g) >> 8);
            dv[cx] = (u8)((32896u + 112u * r - 94u * g - 18u * b) >> 8);
        }
    }

    if (out_w) {
        *out_w = ow;
    }

    if (out_h) {
        *out_h = oh;
    }

    if (out_gpu) {
        *out_gpu = 0;
    }

    return 1;
}

void wm_perf(int reset, u64 *frames, u64 *us, u64 *longest)
{
    *frames = s_perf_frames;
    *us = s_perf_us;
    *longest = s_perf_max;

    if (reset) {
        s_perf_frames = s_perf_us = s_perf_max = 0;
    }
}

void wm_stats(void)
{
    u64 avg = s_frames ? s_us_total / s_frames : 0;
    char st[160];
    gpudev_display()->status(st, sizeof st);
    kprintf("  %dx%d, %llu frames, avg %llu.%02llu ms, max %llu.%02llu ms, last %llu.%02llu ms, "
            "cursor %d,%d, "
            "direct %llu rows\n  backend: %s\n",
            g_scr_w, g_scr_h, s_frames, avg / 1000, avg % 1000 / 10, s_us_max / 1000,
            s_us_max % 1000 / 10, s_us_last / 1000, s_us_last % 1000 / 10, s_mx, s_my,
            s_direct_rows, st);
    for (int i = s_nz - 1; i >= 0; i--) {
        const Window *w = s_z[i];
        Rect c = wm_client_rect(w);
        kprintf("  %-10s \"%s\" at %d,%d client %dx%d%s%s%s%s%s\n",
                w->owner ? w->owner->name : "kernel", w->title, w->r.x0, w->r.y0, c.x1 - c.x0,
                c.y1 - c.y0, w == s_focus ? " focus" : "", !w->visible ? " hidden" : "",
                w->minimized ? " minimized" : "", w->maximized ? " maximized" : "",
                w->gpu_surf.active
                    ? (w->gpu_surf.cur.premul_alpha ? " [GPU-WSI alpha]" : " [GPU-WSI]")
                    : "");
    }
    s_frames = s_us_total = s_us_max = s_direct_rows = 0;
}

/* ----------------------------------------------------------------- init */

/* Signed distance to a closed polygon (< 0 inside, > 0 outside). */
static float sd_poly(float px, float py, const float *vx, const float *vy, int n)
{
    float d2 = 1e9f;
    int inside = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float ex = vx[j] - vx[i], ey = vy[j] - vy[i];
        float wx = px - vx[i], wy = py - vy[i];
        float el2 = ex * ex + ey * ey;

        float t = el2 > 0 ? (wx * ex + wy * ey) / el2 : 0;
        if (t < 0) {
            t = 0;
        }

        if (t > 1) {
            t = 1;
        }

        float bx = wx - ex * t, by = wy - ey * t;

        float bd2 = bx * bx + by * by;
        if (bd2 < d2) {
            d2 = bd2;
        }

        if (((vy[i] > py) != (vy[j] > py)) &&
            (px < (vx[j] - vx[i]) * (py - vy[i]) / (vy[j] - vy[i]) + vx[i])) {
            inside = !inside;
        }
    }
    float d = gfx_sqrt(d2);
    return inside ? -d : d;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static void make_arrow_cursor(void)
{
    static const float vx[7] = {1.5f, 1.5f, 5.4f, 8.2f, 10.6f, 7.8f, 12.8f};
    static const float vy[7] = {1.5f, 17.0f, 13.4f, 19.3f, 18.2f, 12.4f, 12.4f};
    for (int y = 0; y < CUR; y++) {
        for (int x = 0; x < CUR; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float d = sd_poly(px, py, vx, vy, 7);
            float ds = sd_poly(px - 1.2f, py - 1.9f, vx, vy, 7);
            float fill_a = clamp01(0.45f - d);
            float out_a = clamp01(1.45f - d);
            float sh_a = clamp01((2.2f - ds) / 2.2f);
            sh_a = sh_a * sh_a * 0.34f;
            /* Composite shadow -> dark outline -> crisp light fill (straight alpha). */
            u32 col = 0x05060C;
            float a = sh_a;

            if (out_a > 0) {
                float na = out_a + a * (1.0f - out_a);
                if (na > 0) {
                    u32 w = (u32)(out_a / na * 255.0f + 0.5f);
                    col = gfx_mix(C_CRUST, col, w);
                    a = na;
                }
            }

            if (fill_a > 0) {
                float na = fill_a + a * (1.0f - fill_a);
                if (na > 0) {
                    u32 w = (u32)(fill_a / na * 255.0f + 0.5f);
                    col = gfx_mix(0xF2F5FF, col, w);
                    a = na;
                }
            }

            u32 ai = (u32)(clamp01(a) * 255.0f + 0.5f);
            s_cursor[CUR_ARROW][y * CUR + x] = ai ? ((ai << 24) | col) : 0;
        }
    }
}

static void make_cursor(int shape, const char *const *art, int rows, int transpose, int mirror)
{
    u32 tmp[CUR * CUR];
    memset(tmp, 0, sizeof tmp);
    for (int y = 0; y < rows; y++) {
        for (int x = 0; art[y][x]; x++) {
            int cols = (int)kstrlen(art[y]);
            int dx = (mirror ? cols - 1 - x : x) + 1, dy = y + 1;
            u32 c = art[y][x] == '#' ? 0xFFF2F5FFu : art[y][x] == 'o' ? (0xFF000000u | C_CRUST) : 0;

            if (transpose) {
                int t = dx;
                dx = dy;
                dy = t;
            }

            if (dx < CUR && dy < CUR) {
                tmp[dy * CUR + dx] = c;
            }
        }
    }
    /* Add a subtle 1-pixel offset soft shadow behind the resize arrows. */
    for (int y = 0; y < CUR; y++) {
        for (int x = 0; x < CUR; x++) {
            if (tmp[y * CUR + x]) {
                s_cursor[shape][y * CUR + x] = tmp[y * CUR + x];
            } else {
                int sh = 0;

                if (y > 0 && x > 0 && tmp[(y - 1) * CUR + (x - 1)]) {
                    sh += 48;
                }

                if (y > 1 && x > 0 && tmp[(y - 2) * CUR + (x - 1)]) {
                    sh += 28;
                }

                if (y > 0 && tmp[(y - 1) * CUR + x]) {
                    sh += 24;
                }

                if (sh > 80) {
                    sh = 80;
                }

                s_cursor[shape][y * CUR + x] = sh ? (((u32)sh << 24) | 0x05060C) : 0;
            }
        }
    }
}

static void make_tables(void)
{
    static const char *const ew[9] = {"    #       #",    "   ##       ##",    "  #o#########o#",
                                      " #ooooooooooooo#", "#ooooooooooooooo#", " #ooooooooooooo#",
                                      "  #o#########o#",  "   ##       ##",    "    #       #"};
    static const char *const nwse[13] = {
        "#######      ", "#ooooo#      ", "#oooo#       ", "#ooo#        ", "#oo#o#       ",
        "#o# #o#      ", "##   #o#   ##", "      #o# #o#", "       #o#oo#", "        #ooo#",
        "       #oooo#", "      #ooooo#", "      #######"};
    make_arrow_cursor();
    make_cursor(CUR_EW, ew, 9, 0, 0);
    make_cursor(CUR_NS, ew, 9, 1, 0);
    make_cursor(CUR_NWSE, nwse, 13, 0, 0);
    make_cursor(CUR_NESW, nwse, 13, 0, 1);

    /* Two-component shadow (tight contact + wide cubic ambient halo), for
       focused/popup windows and softer elevation for background windows. */
    for (int dy = 0; dy < SH_K; dy++) {
        for (int dx = 0; dx < SH_K; dx++) {
            float d = gfx_sqrt((float)(dx * dx + dy * dy)) - RADIUS;
            float f;

            if (d <= 0) {
                f = 1.0f;
            } else if (d >= SHADOW) {
                f = 0.0f;
            } else {
                float t1 = d < 8.0f ? 1.0f - d / 8.0f : 0.0f;
                float t2 = 1.0f - d / (float)SHADOW;
                f = 0.42f * t1 * t1 + 0.58f * t2 * t2 * t2;
            }

            s_shadow_hi[dy * SH_K + dx] = (u8)(SHADOW_ALPHA_HI * f + 0.5f);
            s_shadow_lo[dy * SH_K + dx] = (u8)(SHADOW_ALPHA_LO * f + 0.5f);
        }
    }
    /* Corner coverage, and the ring one pixel wide just inside it. */
    for (int j = 0; j < RADIUS; j++) {
        for (int i = 0; i < RADIUS; i++) {
            float dx = RADIUS - i - 0.5f, dy = RADIUS - j - 0.5f, d = gfx_sqrt(dx * dx + dy * dy);
            float out = RADIUS - d + 0.5f, in = RADIUS - 1 - d + 0.5f;
            out = out < 0 ? 0 : out > 1 ? 1 : out;
            in = in < 0 ? 0 : in > 1 ? 1 : in;
            s_corner[j * RADIUS + i] = (u8)(out * 255);
            s_ring[j * RADIUS + i] = (u8)((1 - in) * 255);
        }
    }
}

void gui_init(void)
{
    i32 w = (i32)g_boot.fb_width, h = (i32)g_boot.fb_height;
    if (!g_fb || w < 640 || h < 400 || w > MAX_SCR_W || (i32)g_boot.fb_pitch < w) {
        return;
    }

    if (!gfx_alloc_pitch(&s_back, w, h, (i32)g_boot.fb_pitch)) {
        return;
    }

    s_fb.px = g_fb;
    s_fb.w = g_scr_w = w;
    s_fb.h = g_scr_h = h;
    s_fb.pitch = (i32)g_boot.fb_pitch;
    s_mx = w / 2;
    s_my = h / 2;
    clamp_cursor();
    make_tables();
    g_gui = 1;
    desktop_init();
    add_dirty(rect(0, 0, w, h));

    if (!thread_create("wm", wm_main, NULL, NULL, as_kernel(), 1)) {
        panic("cannot start the window manager");
    }
}

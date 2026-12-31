/* gui.h -- graphics primitives, fonts, the window manager and the desktop.
 *
 * Pixels are 0x00RRGGBB everywhere (the layout of a BGRX framebuffer, which
 * is what UEFI GOP normally provides; an RGBX framebuffer is converted when
 * a frame is presented). Rectangles are half-open: [x0, x1) x [y0, y1).
 *
 * Threading: the window manager runs in its own high-priority kernel thread.
 * The kernel is not preemptible, so every function here may be called from
 * any thread without locks; none of them blocks unless it says so.
 */
#pragma once
#include "kernel.h"

/* ---------------------------------------------------------------- gfx.c */
typedef struct Rect {
    i32 x0, y0, x1, y1;
} Rect;
typedef struct Surface {
    u32 *px;
    i32 w, h, pitch;
} Surface; /* pitch in pixels */

typedef struct Glyph {
    u8 w, h;
    i8 dx, dy;
    u8 adv;
    u32 off;
} Glyph; /* 8-bit alpha bitmap at data + off */
typedef struct ExtGlyph {
    u32 cp;
    Glyph g;
} ExtGlyph;
typedef struct Font {
    i32 height, ascent, advance; /* line height, baseline, cell/average width */
    const Glyph *glyphs;         /* 32..126 -> 0..94, 160..255 -> 95..190 */
    const u8 *data;
    const ExtGlyph *ext; /* sorted extra Unicode glyphs (cp >= 0x100) */
    u32 ext_count;
} Font;
extern const Font font_mono, font_bold, font_large;
extern const Font font_ui, font_ui_bold, font_ui_sm, font_ui_lg;

static __inline Rect rect(i32 x0, i32 y0, i32 x1, i32 y1)
{
    Rect r = {x0, y0, x1, y1};
    return r;
}
static __inline Rect rect_wh(i32 x, i32 y, i32 w, i32 h)
{
    Rect r = {x, y, x + w, y + h};
    return r;
}
static __inline int rect_empty(Rect r) { return r.x0 >= r.x1 || r.y0 >= r.y1; }
static __inline int rect_has(Rect r, i32 x, i32 y)
{
    return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1;
}
static __inline Rect rect_and(Rect a, Rect b)
{
    if (b.x0 > a.x0) {
        a.x0 = b.x0;
    }

    if (b.y0 > a.y0) {
        a.y0 = b.y0;
    }

    if (b.x1 < a.x1) {
        a.x1 = b.x1;
    }

    if (b.y1 < a.y1) {
        a.y1 = b.y1;
    }

    return a;
}
static __inline Rect rect_or(Rect a, Rect b) /* bounding box; an empty rect is the identity */
{
    if (rect_empty(a)) {
        return b;
    }

    if (rect_empty(b)) {
        return a;
    }

    if (b.x0 < a.x0) {
        a.x0 = b.x0;
    }

    if (b.y0 < a.y0) {
        a.y0 = b.y0;
    }

    if (b.x1 > a.x1) {
        a.x1 = b.x1;
    }

    if (b.y1 > a.y1) {
        a.y1 = b.y1;
    }

    return a;
}
static __inline Rect rect_move(Rect r, i32 dx, i32 dy)
{
    r.x0 += dx;
    r.x1 += dx;
    r.y0 += dy;
    r.y1 += dy;
    return r;
}
static __inline Rect rect_grow(Rect r, i32 d)
{
    r.x0 -= d;
    r.y0 -= d;
    r.x1 += d;
    r.y1 += d;
    return r;
}

/* a over b with weight t (0 = all b .. 255 = all a) */
static __inline u32 gfx_mix(u32 a, u32 b, u32 t)
{
    u32 s = t + (t >> 7), i = 256 - s; /* 0..256, so 255 is exact */
    return ((((a & 0xFF00FF) * s + (b & 0xFF00FF) * i) >> 8) & 0xFF00FF) |
           ((((a & 0x00FF00) * s + (b & 0x00FF00) * i) >> 8) & 0x00FF00);
}
/* Gamma-corrected (linear-light) text alpha blend (fg over bg, coverage a 0..255). */
u32 gfx_mix_text(u32 fg, u32 bg, u32 a);

/* Every drawing call is clipped to clip (NULL = the whole surface) and to
   the surface itself. */
int gfx_alloc(Surface *s, i32 w, i32 h); /* page-backed pixels; 0 = out of memory */
int gfx_alloc_pitch(Surface *s, i32 w, i32 h, i32 pitch);
void gfx_free(Surface *s);
Surface gfx_sub(const Surface *s, Rect r); /* view of a part of s (r clipped to s) */
void gfx_fill(Surface *s, const Rect *clip, Rect r, u32 color);
void gfx_frame(Surface *s, const Rect *clip, Rect r, u32 color); /* 1-pixel outline */
/* Copy src's rectangle sr to (dx, dy) in dst. */
void gfx_blit(Surface *dst, const Rect *clip, i32 dx, i32 dy, const Surface *src, Rect sr);
/* Anti-aliased filled rounded rectangle (radius 0 = plain, h/2 = pill, a circle if square). */
void gfx_round(Surface *s, const Rect *clip, Rect r, i32 radius, u32 color);
void gfx_round_frame(Surface *s, const Rect *clip, Rect r, i32 radius, u32 color);
void gfx_vgrad(Surface *s, const Rect *clip, Rect r, u32 top, u32 bot);
void gfx_line(Surface *s, const Rect *clip, i32 x0, i32 y0, i32 x1, i32 y1, i32 width, u32 color);
void gfx_ellipse(Surface *s, const Rect *clip, Rect r, u32 fill, int do_fill, u32 line, i32 line_w);
/* Text metrics and rendering (supports both monospace and proportional fonts). */
const Glyph *gfx_glyph_of(const Font *f, u32 cp);
u32 gfx_utf8_next(const char *s, i32 n, i32 *pos);
i32 gfx_cp_w(const Font *f, u32 cp);
i32 gfx_char_w(const Font *f, u8 ch);
i32 gfx_text_w(const Font *f, const char *str, i32 n);
i32 gfx_text_fit(const Font *f, const char *str, i32 n, i32 max_px);
i32 gfx_text(Surface *s, const Rect *clip, i32 x, i32 y, const Font *f, const char *str, i32 n,
             u32 color, i64 bg);
float gfx_sqrt(float x);

/* The theme (Catppuccin Mocha). */
#define C_CRUST     0x11111B
#define C_MANTLE    0x181825
#define C_BASE      0x1E1E2E
#define C_SURFACE0  0x313244
#define C_SURFACE1  0x45475A
#define C_SURFACE2  0x585B70
#define C_OVERLAY0  0x6C7086
#define C_OVERLAY1  0x7F849C
#define C_SUBTEXT   0xA6ADC8
#define C_TEXT      0xCDD6F4
#define C_BLUE      0x89B4FA
#define C_LAVENDER  0xB4BEFE
#define C_MAUVE     0xCBA6F7
#define C_PINK      0xF5C2E7
#define C_RED       0xF38BA8
#define C_PEACH     0xFAB387
#define C_YELLOW    0xF9E2AF
#define C_GREEN     0xA6E3A1
#define C_TEAL      0x94E2D5
#define C_ROSEWATER 0xF5E0DC

/* ----------------------------------------------------------------- wm.c */
typedef struct Window Window;

enum {
    WE_MOUSE_MOVE = 1,
    WE_MOUSE_DOWN,
    WE_MOUSE_UP,
    WE_MOUSE_WHEEL,
    WE_MOUSE_LEAVE,
    WE_KEY,
    WE_FOCUS,
    WE_MOVE,
    WE_RESIZE,
    WE_CLOSE,
    WE_DESTROY,
    WE_RAW_MOUSE,
    WE_CAPTURE_LOST,
    WE_CANCEL_MODE
};
typedef struct WmEvent {
    int type;
    i32 x, y;              /* mouse: client coordinates; WE_RESIZE: new client size */
    int button;            /* DOWN/UP: 0 left, 1 right, 2 middle; WHEEL: +/- notches */
    u32 buttons;           /* buttons held (bit 0 left, 1 right, 2 middle) */
    u8 vk, ch, down, mods; /* WE_KEY; WE_FOCUS: down = 1 gained, 0 lost */
    u8 injected;           /* 1 if input originated from Dev Mode injection */
} WmEvent;
/* Called by the window manager thread; must not block for long. */
typedef void (*WmHandler)(Window *w, const WmEvent *e);

#define WF_DECOR        0x001 /* title bar, border, rounded corners, shadow */
#define WF_RESIZE       0x002 /* user can resize and maximise it */
#define WF_TOPMOST      0x004 /* stays above normal windows (panel, menus) */
#define WF_POPUP        0x008 /* menu: shadow + rounded, closes when it loses focus */
#define WF_NOFOCUS      0x010 /* never takes the keyboard focus (panel) */
#define WF_NOLIST       0x020 /* not shown in the panel's window list */
#define WF_GLASS        0x040 /* translucent surface blended over what is below */
#define WF_ALPHA        0x080 /* premultiplied 0xAARRGGBB per-pixel alpha surface */
#define WF_CUSTOM_FRAME 0x100 /* WM_NCCALCSIZE removed OS titlebar; keep shadow/rounded/resize */
#define WF_SYSTEM_PANEL \
    0x200 /* kernel-only taskbar layer; always above all ring-3 windows (CAPGPU-4) */

typedef struct WinGpuFrame {
    void *ctx;        /* owning GpuCtx * */
    u64 vram_off;     /* VRAM offset in ctx */
    u64 vram_mc;      /* GPU MC addr = s_fb_start + vram_off */
    u64 gfx_fence;    /* GFX0 completion fence */
    u64 tick;         /* g_ticks when presented */
    u64 gen;          /* present_gen assigned to this frame */
    i32 ox, oy;       /* client-relative offset (child HWND support) */
    i32 w, h;         /* surface size in pixels */
    u32 pitch_px;     /* row stride in pixels */
    int swap_rb;      /* 1 if RGBA (swap R/B to BGRX) */
    int premul_alpha; /* 1 if premultiplied ARGB per-pixel alpha */
} WinGpuFrame;

typedef struct WinGpuSurf {
    int active;
    WinGpuFrame cur; /* latest completed frame ready for MEC0 */
    int has_pend;
    WinGpuFrame pend; /* oldest in-flight pending frame (drives 2 s timeout) */
    int has_next;
    WinGpuFrame next; /* newest waiting frame (never clobbers pend/pend.tick) */
    u64 present_gen;  /* incremented on each PetraGpuPresentWindow */
    u64 composed_gen; /* updated when wm_main composites cur.gen */
} WinGpuSurf;

struct Window {
    int used;
    u32 flags;
    int visible, minimized, maximized;
    Rect r;          /* outer rectangle on the screen */
    Rect restore;    /* r before it was maximised */
    Surface surf;    /* the whole window including decorations */
    u32 bg;          /* fills newly exposed client area on resize */
    u8 alpha;        /* constant window opacity (0..255; 255 = opaque) */
    u8 has_colorkey; /* 1 if LWA_COLORKEY transparency is active */
    u32 colorkey;    /* 0x00RRGGBB transparent color key */
    char title[64];
    struct Process *owner; /* NULL = belongs to the kernel */
    Window *owner_win;     /* Win32 owned top-level window stays above owner_win */
    WmHandler handler;
    void *user;
    i32 min_w, min_h; /* minimum client size */
    Rect pending;     /* resize in progress: applied at the next frame */
    int has_pending;
    u64 gpu_mirror_mc; /* VRAM mirror for w->surf in GPU compositor mode */
    u64 gpu_mirror_bytes;
    i32 gpu_dirty_y0; /* dirty row range [y0, y1) in w->surf for SDMA0 */
    i32 gpu_dirty_y1;
    WinGpuSurf gpu_surf; /* zero-copy Vulkan swapchain VRAM surface */
};

#define MAX_WIN    64
#define WM_TITLE_H 30
#define WM_BORDER  1
#define PANEL_H    36

extern i32 g_scr_w, g_scr_h;

/* x, y: outer position (negative = let the window manager place it). cw, ch:
   client size. Not visible until wm_show(). NULL if out of windows/memory. */
Window *wm_create(const char *title, i32 x, i32 y, i32 cw, i32 ch, u32 flags, WmHandler handler,
                  void *user, struct Process *owner);
void wm_destroy(Window *w); /* sends WE_DESTROY to the handler first */
void wm_destroy_owned(struct Process *p);
void wm_show(Window *w, int show);
void wm_raise(Window *w);
void wm_focus(Window *w); /* raise, un-minimise, give it the keyboard */
void wm_minimize(Window *w);
void wm_toggle_max(Window *w);
void wm_set_title(Window *w, const char *title);
void wm_move(Window *w, i32 x, i32 y);
void wm_resize(Window *w, i32 cw, i32 ch); /* takes effect at once, sends WE_RESIZE */
Surface wm_client(Window *w);              /* the client area; valid until the window is resized */
Rect wm_client_rect(const Window *w);      /* on the screen */
void wm_damage(Window *w, Rect r);         /* client coordinates: this part changed */
void wm_damage_all(Window *w);
void wm_request_frame(void); /* something wants a redraw at the next frame */
Window *wm_focused(void);
Window *wm_window_at(i32 x, i32 y);
void wm_cursor_pos(i32 *x, i32 *y);
void wm_raw_mouse_totals(i64 *dx, i64 *dy, i64 *dz);
void wm_set_cursor_pos(i32 x, i32 y);
void wm_input_key(u8 vk, int down); /* GetAsyncKeyState state of a key or mouse button */
void wm_key_snapshot(u8 ks[256]);   /* that state as GetKeyboardState bytes */
void wm_set_cursor_visible(int visible);
void wm_set_clip(const Rect *r);
void wm_get_clip(Rect *r);
void wm_set_app_capture(Window *w);
void wm_clear_app_capture(struct Process *owner);
void wm_set_custom_frame(Window *w, int custom);
void wm_begin_drag(Window *w, int resize, int edges);
/* Every window, in a stable order: returns the one after prev (NULL to start). */
Window *wm_next(Window *prev);
void wm_stats(void); /* shell command "wm": windows and frame timings */
/* Frames drawn since the last call with reset set, their time and the longest, in microseconds
 * (perf.c). */
void wm_perf(int reset, u64 *frames, u64 *us, u64 *longest);
const Surface *wm_backbuffer(void); /* composited desktop surface (g_scr_w x g_scr_h) */
int wm_capture_i420(u8 *dst_contig, u32 max_bytes, u32 scale_shift, u32 *out_w, u32 *out_h,
                    int *out_gpu);
void wm_capture_release(void);
int wm_capture_release_sync(void);
void win32_capture_request_stop(int immediate);
void wm_query_display(void *out_abi); /* fills PetraDisplayStateAbi */
int wm_set_display_mode(u32 w, u32 h, u32 hz);
void win32_broadcast_display_change(u32 w, u32 h);
int gui32_proc_focused(void); /* 1 = a window of the current process has the focus */
int gui32_hwnd_target(u64 hwnd, Window **out_wm, i32 *out_ox, i32 *out_oy, Rect *out_clip);
int wm_gpu_present(Window *w, void *ctx, u64 vram_off, u64 vram_mc, i32 ox, i32 oy, i32 sw, i32 sh,
                   u32 pitch_px, int swap_rb, int premul_alpha, u64 gfx_fence, int vsync);
int wm_gpu_detach(void *ctx, u64 vram_off, u64 size);
void wm_gpu_notify_ready(void);

/* ------------------------------------------------------------ console.c */
#define CON_LINE_PAD 3 /* extra vertical pixels per terminal row */
/* Draw the console into tgt from now on (the text is kept and re-wrapped to
   the new size). notify() is called when the console first becomes dirty
   after a flush. */
void con_attach(Surface tgt, void (*notify)(void));
void con_detach(void); /* no surface: output only updates the cells */
/* Bring the pixels up to date; returns 1 and the changed rectangle of tgt
   if anything was drawn. */
int con_flush(Rect *damage);
void con_scroll_by(i32 delta); /* >0: up into history, <0: toward bottom */
void con_scroll_to(u32 off);   /* 0 = live bottom */
void con_scroll_info(u32 *total, u32 *visible, u32 *off);
void con_set_focused(int focused);
#define CON_SEL_NONE  0
#define CON_SEL_MOUSE 1
#define CON_SEL_LINE  2
u64 con_live_abs_row(u32 screen_y);
void con_cell_from_xy(i32 x, i32 y, u64 *abs_row, u32 *col);
void con_set_sel(int kind, u64 r0, u32 c0, u64 r1, u32 c1);
void con_clear_sel(void);
int con_has_sel(void);
u32 con_copy_sel(void);
void con_select_word_at(u64 abs_row, u32 col);
int con_is_open(int id);
void con_title_of(int id, char *out, usize cap);
usize con_read_text(int id, char *out, usize cap, int max_lines);

/* Kernel-native Computer Use shell helpers (user32_misc.c) */
void ui_agent_cmd(const char *arg);
void ui_tree_dump_cmd(void);

/* ------------------------------------------------------------ desktop.c */
void desktop_init(void);              /* wallpaper, panel, terminal */
void desktop_on_resize(i32 w, i32 h); /* live resolution switch: wallpaper + taskbar */
const Surface *desktop_wallpaper(void);
void desktop_draw_wallpaper(Surface *s); /* integers only, no allocation: boot.c runs it too */
void desktop_frame(void);           /* before every frame: flush the terminal, update the panel */
void desktop_windows_changed(void); /* the window list, focus or a title changed */
void desktop_audio_changed(void);   /* audio volume, mute, or active device changed */
void desktop_tx_changed(void);      /* transactional sandbox pill state changed */
void desktop_toggle_palette(void);  /* Super+Space unified command palette */
void desktop_reload_apps_cfg(void);
void desktop_reload_taskbar_cfg(void);
void desktop_toggle_menu(void);
void desktop_toggle_menu_ex(int injected);
void desktop_proc_exit(struct Process *p); /* release modal dialog slots owned by exiting process */
/* Show the first terminal if it is hidden, else open a new terminal window
   with its own console and shell (Applications menu "Terminal", Super+Enter). */
void desktop_open_terminal(void);
void desktop_screenshot(void);             /* async screenshot to C:\screenshots\ with toast */
void desktop_toggle_record(int autostart); /* launch/toggle built-in OS screen recorder */
u32 desktop_set_rec_state(int active,
                          u32 elapsed_sec); /* update taskbar REC pill; returns toggle seq */
u32 desktop_set_rec_owner(int active,
                          u32 elapsed_sec); /* kernel-only REC pill activation/deactivation */
int desktop_is_rec_pid(u32 pid);
int desktop_consume_rec_autostart(u32 pid);
u32 desktop_get_rec_toggle_seq(void);
int desktop_screenshot_sync(const char *path, char *out_path, usize out_cap, u64 *out_bytes);
int desktop_screenshot_encode(int (*write_cb)(void *ctx, const void *buf, u64 n), void *ctx,
                              u64 *out_bytes);
void desktop_toast(const char *msg, u32 accent);
void desktop_toast_problem(const char *msg); /* a click opens the Compatibility page of Settings */
u64 desktop_next_wake(void);                 /* tick at which the panel needs a redraw */
/* Modal message box. type = MB_* (0 OK, 1 OK/Cancel, 4 Yes/No). Blocks the
   calling thread; returns IDOK 1, IDCANCEL 2, IDYES 6 or IDNO 7. */
int gui_msgbox(const char *title, const char *text, u32 type, struct Process *owner);
int gui_msgbox_ex(const char *title, const char *text, const int *ids, const char *const *labels,
                  int nbtn, int default_id, int allow_cancel, struct Process *owner);
/* Hardware-input-only modal prompt: WF_SYSTEM_PANEL, hidden from UI automation,
   ignores injected input, fails closed (returns 2 = Cancel) when GUI is inactive. */
int gui_msgbox_secure(const char *title, const char *text, const int *ids,
                      const char *const *labels, int nbtn, int default_id, struct Process *waiter);
int desktop_secure_prompt_active(void);
int wm_caller_has_hw_input(struct Process *p);
/* Modal file open/save/folder dialog. mode: 0=Open, 1=Save, 2=Pick folder,
   optionally OR'd with GUI_FILEDLG_OVERWRITE_PROMPT in Save mode.
   Blocks the calling thread; returns 1 on OK (writing full path to out_path) or 0 on Cancel. */
#define GUI_FILEDLG_OVERWRITE_PROMPT 0x100
int gui_filedlg(const char *title, int mode, const char *dir_in, const char *name_in,
                const char *def_ext, struct Process *owner, char *out_path, usize out_cap);
void gui_about(void);
/* The dialogs that the kernel draws for programs, for PetraUiTreeQuery and PetraUiSendInput: number
   slot of message boxes, and of file dialogs. NULL: not open. serial tells one dialog from the
   next; item is called for each text ('t'), button ('b') and text box ('e'); r in client
   coordinates. */
typedef void (*UiItemFn)(void *ctx, char kind, const char *s, i32 n, Rect r);
#define UI_MSGBOXES 4
#define UI_FILEDLGS 2
Window *gui_msgbox_ui(int slot, u32 *serial, UiItemFn item, void *ctx);
Window *gui_filedlg_ui(int slot, u32 *serial, UiItemFn item, void *ctx);
extern u32 g_ui_dialog_serial;

/* ------------------------------------------------- user32_*.c, gdi32_*.c */
/* The user32.dll and gdi32.dll exports implemented by these files.
   X: real function; XS: reviewed stub with reason; XSU: unreviewed stub. */
#define USER32_LIST(X, XS, XSU)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        \
    X(RegisterClassA)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  \
    X(RegisterClassExA)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
    X(RegisterClassW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  \
    X(RegisterClassExW) X(CreateWindowExA) X(CreateWindowExW) X(DestroyWindow) X(ShowWindow) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        \
        UpdateWindow) X(GetMessageA) X(GetMessageW) X(PeekMessageA) X(PeekMessageW) X(WaitMessage)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     \
        X(TranslateMessage) X(DispatchMessageA) X(DispatchMessageW) X(DefWindowProcA) X(DefWindowProcW) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             \
            CallWindowProcA) X(CallWindowProcW) X(PostQuitMessage) X(PostMessageA) X(PostMessageW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     \
            X(SendMessageA) X(SendMessageW) X(BeginPaint) X(EndPaint) X(GetDC) X(ReleaseDC) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         \
                InvalidateRect) X(ValidateRect) X(InvalidateRgn) X(RedrawWindow) X(GetClientRect)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      \
                X(GetWindowRect) X(SetWindowTextA) X(SetWindowTextW) X(GetWindowTextA) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              \
                    GetWindowTextW) X(GetWindowTextLengthA) X(GetWindowTextLengthW) X(EnableWindow) X(BringWindowToTop) X(GetWindowPlacement)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          \
                    X(SetWindowPlacement) X(GetPropW) X(SetPropW) X(RemovePropW) X(SetTimer) X(KillTimer) XSU(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         \
                        LoadCursorA) XSU(LoadCursorW) XSU(LoadIconA) XSU(LoadIconW) XSU(LoadImageW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    \
                        XSU(SetCursor) XSU(GetCursor) X(GetCursorInfo) XSU(CreateCursor) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            \
                            GetIconInfo) XSU(DrawIconEx) X(SetCursorPos) X(ShowCursor)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 \
                            X(ClipCursor) X(GetClipCursor) XSU(DestroyCursor) XSU(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     \
                                DestroyIcon) XSU(CreateIconIndirect) XSU(TrackMouseEvent) X(GetSystemMetrics)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          \
                                X(GetSystemMetricsForDpi) X(GetDpiForWindow) X(IsProcessDPIAware) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   \
                                    GetSysColor) X(GetSysColorBrush) X(FillRect) X(FrameRect) X(DrawTextA)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             \
                                    X(DrawTextW) X(GetWindowLongPtrA) X(SetWindowLongPtrA) X(GetWindowLongPtrW) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     \
                                        SetWindowLongPtrW) X(GetWindowLongA) X(SetWindowLongA) X(GetWindowLongW) X(SetWindowLongW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     \
                                        X(MoveWindow) X(SetWindowPos) X(GetKeyboardLayout) X(GetKeyboardLayoutList) X(ToUnicodeEx) X(ToUnicode) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     \
                                            ToAscii) X(MapVirtualKeyA) X(MapVirtualKeyW) X(MapVirtualKeyExA) X(MapVirtualKeyExW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       \
                                            X(CharNextExA) X(CharUpperA) X(CharUpperW) X(CharLowerA) X(CharLowerW) X(CharUpperBuffA) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
                                                CharUpperBuffW) X(CharLowerBuffA) X(CharLowerBuffW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    \
                                                X(LoadStringA) X(LoadStringW) X(wsprintfW) X(wvsprintfW) X(SetCapture) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              \
                                                    GetCapture) X(ReleaseCapture) X(ScreenToClient)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    \
                                                    X(ClientToScreen) X(MapWindowPoints) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            \
                                                        ChildWindowFromPoint) X(GetTopWindow)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          \
                                                        X(GetNextWindow) X(SetScrollInfo) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           \
                                                            GetScrollInfo) X(SetScrollPos) X(GetScrollPos) X(SetScrollRange)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           \
                                                            X(GetScrollRange) X(ShowScrollBar) X(AdjustWindowRect) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  \
                                                                AdjustWindowRectEx) X(MessageBoxA)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     \
                                                                X(MessageBoxW) X(SetFocus) X(GetFocus) X(IsWindow) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  \
                                                                    IsWindowVisible) X(IsWindowEnabled) X(IsIconic) X(IsZoomed) X(IsChild) XSU(IsHungAppWindow) X(IsWindowUnicode) X(GetForegroundWindow) X(SetForegroundWindow) X(GetActiveWindow) X(GetDesktopWindow) X(GetParent) X(SetParent) X(GetAncestor) X(GetWindow) X(GetWindowThreadProcessId) X(WindowFromPoint) X(ChildWindowFromPointEx) X(FindWindowA) X(EnumWindows) X(EnumChildWindows) X(RealGetWindowClassW) X(GetClassNameA) X(GetClassNameW) X(GetClassLongPtrA) X(GetClassLongPtrW) X(SetClassLongPtrA) X(SetClassLongPtrW) X(GetClassInfoW) X(GetClassInfoExW) X(UnregisterClassW) X(GetUpdateRect) XSU(SetWindowRgn) X(SetLayeredWindowAttributes) X(UpdateLayeredWindow) X(UpdateLayeredWindowIndirect) XSU(FlashWindowEx) XSU(AttachThreadInput) X(GetQueueStatus) XSU(GetMessageExtraInfo) X(PostThreadMessageW) XSU(ChangeWindowMessageFilterEx) X(GetDoubleClickTime) X(GetCaretBlinkTime) XSU(CreateCaret) XSU(DestroyCaret) XSU(ShowCaret) XSU(HideCaret) XSU(SetCaretPos) X(OpenClipboard) X(CloseClipboard) X(EmptyClipboard) X(GetClipboardData) X(SetClipboardData) \
                                                                    X(IsClipboardFormatAvailable) X(EnumClipboardFormats) X(CountClipboardFormats) X(GetClipboardOwner) X(RegisterClipboardFormatA) X(RegisterClipboardFormatW) X(GetClipboardFormatNameA) X(GetClipboardFormatNameW) XSU(SetClipboardViewer) XSU(ChangeClipboardChain) X(GetDlgCtrlID) X(GetDlgItem) X(SetDlgItemTextA) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            \
                                                                        SetDlgItemTextW) X(GetDlgItemTextA) X(GetDlgItemTextW) X(SetDlgItemInt) X(GetDlgItemInt) X(SendDlgItemMessageA) X(SendDlgItemMessageW) X(CheckDlgButton) X(IsDlgButtonChecked) X(GetNextDlgTabItem) X(IsDialogMessageA) X(IsDialogMessageW) X(DefDlgProcA) X(DefDlgProcW) X(DialogBoxParamA) X(DialogBoxParamW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
                                                                        X(DialogBoxIndirectParamA) X(DialogBoxIndirectParamW) X(CreateDialogParamA) X(CreateDialogParamW) X(CreateDialogIndirectParamA) X(CreateDialogIndirectParamW) X(EndDialog) X(GetDialogBaseUnits) XSU(GetMenu) XSU(SetMenu) XSU(CreateMenu) XSU(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
                                                                            CreatePopupMenu) XSU(DestroyMenu) XSU(DrawMenuBar) XSU(GetSystemMenu) XSU(EnableMenuItem)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  \
                                                                            XSU(AppendMenuW) XSU(InsertMenuW) XSU(ModifyMenuW) XSU(RemoveMenu) XSU(GetMenuItemInfoW) XSU(SetMenuItemInfoW) XSU(TrackPopupMenu) XSU(TrackPopupMenuEx) XSU(SetWindowDisplayAffinity) X(RegisterWindowMessageA) X(RegisterWindowMessageW) X(MonitorFromWindow) X(MonitorFromPoint) X(MonitorFromRect) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  \
                                                                                GetMonitorInfoA) X(GetMonitorInfoW) X(EnumDisplayMonitors) X(EnumDisplayDevicesW) X(EnumDisplaySettingsExW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            \
                                                                                XSU(ChangeDisplaySettingsExW) X(SystemParametersInfoA) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              \
                                                                                    SystemParametersInfoW) XSU(SendInput) X(RegisterRawInputDevices)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   \
                                                                                    X(GetRawInputData) X(GetRawInputDeviceList) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     \
                                                                                        GetRawInputDeviceInfoW) XSU(RegisterTouchWindow)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               \
                                                                                        XSU(UnregisterTouchWindow) XSU(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
                                                                                            IsTouchWindow) XSU(CloseTouchInputHandle)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  \
                                                                                            XSU(GetTouchInputInfo) XSU(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
                                                                                                GetProcessWindowStation)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               \
                                                                                                XSU(GetUserObjectInformationW) XSU(SetWindowsHookExW) XSU(UnhookWindowsHookEx) XSU(CallNextHookEx) XSU(RegisterDeviceNotificationW) XSU(UnregisterDeviceNotification) XSU(RegisterPowerSettingNotification) XSU(UnregisterPowerSettingNotification) X(MsgWaitForMultipleObjects) X(MsgWaitForMultipleObjectsEx) XSU(MessageBeep) X(CharToOemA) X(CharToOemW) X(OemToCharA) X(OemToCharW) X(CharToOemBuffA) X(CharToOemBuffW) X(OemToCharBuffA) X(OemToCharBuffW) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    \
                                                                                                    CharNextA) X(CharNextW) X(CharPrevA)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               \
                                                                                                    X(CharPrevW) XSU(CheckMenuItem) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 \
                                                                                                        CheckRadioButton) XSU(GetSubMenu)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              \
                                                                                                        XSU(GetMenuItemCount)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          \
                                                                                                            X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         \
                                                                                                                DrawFocusRect) X(DrawTextExA) X(DrawTextExW) X(DrawEdge) X(DrawFrameControl) XSU(LoadAcceleratorsA) XSU(LoadAcceleratorsW) XSU(TranslateAcceleratorA) XSU(TranslateAcceleratorW) X(SetActiveWindow) XSU(SetThreadDpiAwarenessContext) X(SystemParametersInfoForDpi) XSU(NotifyWinEvent) XSU(SetWinEventHook) XSU(UnhookWinEvent) XSU(CreateIconFromResource) XSU(CreateIconFromResourceEx)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             \
                                                                                                                XSU(LoadBitmapA)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       \
                                                                                                                    XSU(LoadBitmapW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   \
                                                                                                                        XSU(LoadCursorFromFileA)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       \
                                                                                                                            XSU(LoadCursorFromFileW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   \
                                                                                                                                X(GetLastInputInfo)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    \
                                                                                                                                    X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 \
                                                                                                                                        GetMessagePos) X(ScrollWindowEx) X(VkKeyScanA) X(VkKeyScanW) X(GetIconInfoExA) X(GetIconInfoExW) XSU(CreateIcon) X(CopyImage) XSU(ExitWindowsEx) X(IsCharAlphaA) X(IsCharAlphaW) X(IsCharAlphaNumericA) X(IsCharAlphaNumericW) X(FindWindowW) X(FindWindowExA) X(FindWindowExW) XSU(FlashWindow) XSU(GetLastActivePopup) XSU(GetComboBoxInfo) XSU(LoadMenuA) XSU(LoadMenuW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    \
                                                                                                                                        XSU(DeleteMenu)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
                                                                                                                                            XSU(GetMenuItemID)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         \
                                                                                                                                                XSU(GetMenuState) XSU(InsertMenuItemW) X(MessageBoxIndirectA) X(MessageBoxIndirectW) XSU(SetProcessDefaultLayout) XSU(WaitForInputIdle) XSU(keybd_event) X(GetMessageTime) XSU(InSendMessage) XSU(InSendMessageEx) XSU(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
                                                                                                                                                    ReplyMessage)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      \
                                                                                                                                                    X(SendNotifyMessageW)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              \
                                                                                                                                                        X(WindowFromDC)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \
                                                                                                                                                            X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         \
                                                                                                                                                                EnumThreadWindows) X(EnumDisplayDevicesA) X(EnumDisplaySettingsA) X(DwmGetCompositionTimingInfo) X(GetGUIThreadInfo) X(GetKeyboardLayoutNameW) X(GetKeyboardLayoutNameA) XSU(CopyIcon) X(SetKeyboardState) XSU(ActivateKeyboardLayout) XSU(LoadKeyboardLayoutA) XSU(UnloadKeyboardLayout) X(GetClassLongA) X(SetClassLongA) X(GetWindowInfo) XSU(GetWindowRgn) XSU(GetWindowRgnBox) XSU(AnimateWindow) XSU(SetSysColors) X(GetPropA) X(SetPropA) X(RemovePropA) XSU(DdeInitializeW) XSU(DdeUninitialize) XSU(DdeCreateStringHandleA) XSU(DdeFreeStringHandle) XSU(DdeCmpStringHandles) XSU(DdeNameService) XSU(DdeQueryStringW) XSU(DdeCreateDataHandle)                                                                                                                                                                                                                                                                                                                               \
                                                                                                                                                                XSU(DdeAccessData) XSU(DdeUnaccessData) X(PackDDElParam) X(                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            \
                                                                                                                                                                    UnpackDDElParam) X(ReuseDDElParam)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 \
                                                                                                                                                                    X(FreeDDElParam)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   \
                                                                                                                                                                        X(PetraUiTreeQuery)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            \
                                                                                                                                                                            X(PetraUiSendInput) \
    X(MapDialogRect) X(GetNextDlgGroupItem) XSU(CopyAcceleratorTableW) XSU(SetWindowContextHelpId) \
    XSU(SetMenuItemBitmaps) X(GetMenuCheckMarkDimensions) XSU(GrayStringW) X(TabbedTextOutW) \
    XSU(WinHelpW)
#define GDI32_LIST(X, XS, XSU)                                                                                                               \
    X(GetStockObject)                                                                                                                        \
    X(CreateSolidBrush)                                                                                                                      \
    X(CreatePatternBrush)                                                                                                                    \
    X(CreatePen) X(ExtCreatePen) X(CreateFontA) X(CreateFontW) X(CreateFontIndirectA) X(                                                     \
        CreateFontIndirectW) X(SelectObject) X(DeleteObject) X(SetTextColor) X(SetBkColor)                                                   \
        X(GetBkColor) X(SetBkMode) X(GetBkMode) X(TextOutA) X(TextOutW) X(ExtTextOutW) X(                                                    \
            GetTextExtentPoint32A) X(GetTextExtentPoint32W) X(GetTextMetricsA) X(GetTextMetricsW)                                            \
            X(GetOutlineTextMetricsW) X(GetTextFaceA) X(GetTextFaceW) X(EnumFontsA) X(EnumFontsW) X(                                         \
                EnumFontFamiliesExA) X(EnumFontFamiliesExW) X(GetCharABCWidthsW) X(GetCharABCWidthsI)                                        \
                X(GetCharABCWidthsFloatW) X(GetGlyphOutlineW) XSU(GetFontData) XSU(                                                          \
                    AddFontMemResourceEx) XSU(RemoveFontMemResourceEx) XSU(AddFontResourceExW)                                               \
                    XSU(RemoveFontResourceExW) X(MoveToEx) X(LineTo) X(Rectangle) X(RoundRect) X(                                            \
                        Ellipse) X(Polygon) X(Polyline) X(PolyPolyline) X(Arc) X(Chord) X(Pie) XSU(PolyBezierTo) XSU(BeginPath) XSU(EndPath) \
                        XSU(CloseFigure) XSU(FillPath) XSU(StrokePath) XSU(SelectClipPath) X(SetPixel) X(                                    \
                            SetPixelV) X(GetPixel) X(CreateCompatibleDC) X(CreateDCW) XSU(ResetDCW) X(DeleteDC)                              \
                            X(SaveDC) X(RestoreDC) X(GdiFlush) X(SetMapMode) X(GetMapMode) X(SetViewportOrgEx) X(                            \
                                OffsetViewportOrgEx) X(GetViewportOrgEx) X(GetDeviceGammaRamp) XSU(SetDeviceGammaRamp)                       \
                                XSU(FillRgn) X(SetViewportExtEx) X(GetViewportExtEx) X(SetWindowOrgEx) X(GetWindowOrgEx) X(                  \
                                    SetWindowExtEx) X(GetWindowExtEx) X(LPtoDP)                                                              \
                                    X(DPtoLP) X(SetTextAlign) XSU(SetGraphicsMode) XSU(SetLayout) X(                                         \
                                        SetPolyFillMode) XSU(SetWorldTransform) X(CreateCompatibleBitmap) X(CreateBitmap)                    \
                                        X(CreateDIBitmap) XSU(SetBitmapBits) X(GetBitmapBits) X(CreatePalette) X(                            \
                                            SelectPalette) XSU(RealizePalette) X(GetSystemPaletteEntries)                                    \
                                            X(GetDeviceCaps) X(CreateRectRgn) X(CreateRectRgnIndirect) X(                                    \
                                                SetRectRgn) X(SelectClipRgn) X(CombineRgn) X(IntersectClipRect)                              \
                                                X(ExcludeClipRect) X(GetClipBox) X(OffsetRgn) X(                                             \
                                                    PtInRegion) X(EqualRgn) X(GetRgnBox) X(CreateDIBSection)                                 \
                                                    X(GetDIBits) X(StretchBlt) X(GetObjectA) X(GetObjectW) X(BitBlt) X(                      \
                                                        PatBlt) X(StretchDIBits) X(SetDIBitsToDevice) XSU(ChoosePixelFormat)                 \
                                                        XSU(DescribePixelFormat) XSU(GetPixelFormat) XSU(SetPixelFormat) XSU(                \
                                                            SwapBuffers) XSU(SetAbortProc) XSU(StartDocW) XSU(EndDoc) XSU(StartPage)         \
                                                            XSU(EndPage) XSU(AbortDoc) XSU(ExtEscape) X(EnumFontFamiliesA) X(                \
                                                                EnumFontFamiliesW) X(GetCharWidthA) X(GetCharWidthW)                         \
                                                                X(GetCharWidth32A) X(GetCharWidth32W) X(                                     \
                                                                    GetTextExtentPointA) X(GetTextExtentPointW) XSU(GetTextCharset)          \
                                                                    X(GetNearestColor) XSU(GetNearestPaletteIndex) X(                        \
                                                                        GetPaletteEntries) XSU(SetPaletteEntries)                            \
                                                                        X(ResizePalette) X(UpdateColors) X(OffsetClipRgn) X(                 \
                                                                            RectInRegion) XSU(SetBrushOrgEx) XSU(SetROP2)                    \
                                                                            XSU(StrokeAndFillPath) X(TranslateCharsetInfo) X(                \
                                                                                GetCurrentObject) XSU(SetStretchBltMode)                     \
                                                                                X(GetGraphicsMode) XSU(                                      \
                                                                                    UnrealizeObject) XSU(SetMiterLimit)                      \
                                                                                    XSU(WidenPath) X(                                        \
                                                                                        CreateICW) XSU(GetICMProfileW)                       \
                                                                                        X(GetWorldTransform) XSU(                            \
                                                                                            ModifyWorldTransform)                            \
                                                                                            X(GetClipRgn) X(ExtSelectClipRgn) X(             \
                                                                                                GetRandomRgn) X(GetRegionData)               \
                                                                                                X(ExtCreateRegion) X(                        \
                                                                                                    GetGlyphIndicesW)                        \
                                                                                                    X(GetTextExtentPointI)                   \
                                                                                                        X(GetCharWidthI)                     \
                                                                                                            X(GetFontUnicodeRanges)          \
                                                                                                                X(GetOutlineTextMetricsA) \
    X(GetTextColor) X(CreateBrushIndirect) XSU(ScaleWindowExtEx) XSU(ScaleViewportExtEx) \
    XSU(RectVisible) XSU(PtVisible)

#define USP10_LIST(X) X(ScriptFreeCache)

void clip_set_text(const char *s, u32 n);
u32 clip_get_text(char *dst, u32 cap);

extern u8 g_keydown[256]; /* input.c: keys held, by virtual-key code */

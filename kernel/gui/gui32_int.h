/* gui32_int.h -- shared by the files that implement user32.dll and gdi32.dll (user32_*.c,
 * gdi32_*.c).
 */
/* user32.dll windows and messages, gdi32.dll drawing.
 *
 * Every API is `u64 Name(u64 *a)` like in win32_int.h (the lists are in gui.h).
 * Windows are top-level only: a Win is a window manager Window plus a window
 * procedure, and lives in one global table (HWND = HWND_BASE + 4*index) so
 * the window manager's event handler can find it from any thread. The rest
 * -- message queue, classes, timers, DCs and GDI objects -- is per process
 * (GuiProc, allocated on first use, Process.gui_state).
 *
 * Rules that keep this safe:
 *   - win_event() runs in the window manager's thread, or inside any wm_*
 *     call: it only queues messages and wakes the owner. It never touches
 *     user memory and never calls user code.
 *   - user_call() and sched_block() let everything else run: the window may
 *     be gone and its surface reallocated afterwards, so window state is
 *     re-checked (Win.serial) and wm_client() is fetched for every drawing
 *     operation, never kept.
 *   - Colours are 0xRRGGBB inside and COLORREF (0x00BBGGRR) at the API.
 */
#pragma once
#include "pe.h"
#include "gui.h"
#include "sync.h"
#include "handles.h"
#include "win_struct.h"

#define MAX_GUI_WIN      256
#define MAX_MSG          2048
#define MAX_CLASS        64
#define MAX_TIMER        128
#define MAX_DC           256
#define MAX_DC_SAVE      8
#define MAX_OBJ          2048
#define MAX_RAW          128
#define MAX_QUIT         32
#define MAX_ACCEL_TABLES 32
#define MAX_DWP_BATCHES  16
#define MAX_ICONS        256
#define MAX_MENUS        512
#define MAX_COORD        32767 /* user coordinates are clamped to +-this */
#define MAX_BITMAP       4096  /* largest bitmap or client area side */
#define MAX_RGN_RECTS    256u  /* 1 page = 256 Rects max for complex regions */

enum {
    SCROLLBAR_DEFAULT_THICKNESS = 16,
    SCROLLBAR_MIN_THUMB_SIZE = 8,
    MENU_BAR_HEIGHT = 22,
    MENU_ITEM_TEXT_LIMIT = 512,
    MENU_TEXT_POOL_MAX_PAGES = 16,
    MENU_POPUP_MAX_DEPTH = 8,
    MENU_RESOURCE_NAME_CAPACITY = 128,
    MENU_VISIT_WORD_BITS = 64,
    MENU_VISIT_WORDS = MAX_MENUS / MENU_VISIT_WORD_BITS,
    MENU_WORD_MASK = 0xFFFFu,
    MOUSE_BUTTON_LEFT = 0,
    MOUSE_BUTTON_RIGHT = 1,
    LPARAM_HIGH_WORD_SHIFT = 16,
    CARET_DEFAULT_BLINK_MS = 530,
    HOVER_DEFAULT_MS = 400,
    BITMAP_BPP_1 = 1,
    BITMAP_BPP_4 = 4,
    BITMAP_BPP_8 = 8,
    BITMAP_BPP_16 = 16,
    BITMAP_BPP_24 = 24,
    BITMAP_BPP_32 = 32,
    BITMAP_RGB_MASK = 0x00FFFFFFu,
    BITMAP_ALPHA_SHIFT = 24,
    BITMAP_RED_SHIFT = 16,
    BITMAP_GREEN_SHIFT = 8,
    BITMAP_ALPHA_OPAQUE = 0xFF000000u,
    BITMAP_CHANNEL_MAX = 255u,
    BITMAP_BLEND_ROUND_HALF = 127u,
    BITMAP_COLOR_BLACK = 0x00000000u,
    BITMAP_COLOR_WHITE = 0x00FFFFFFu,
    BITMAP_MASK_OPAQUE = BITMAP_COLOR_BLACK,
    BITMAP_MASK_TRANSPARENT = BITMAP_COLOR_WHITE,
    BITMAP_RGB555_MASK = 0x1Fu,
    BITMAP_RGB555_RED_SHIFT = 10,
    BITMAP_RGB555_GREEN_SHIFT = 5,
    BITMAP_NIBBLE_MASK = 0x0Fu,
    BITMAP_NIBBLE_SHIFT = 4,
    BITMAP_WORD_ALIGN_BITS = 16,
    BITMAP_WORD_BYTES = 2,
    BITMAP_BITS_PER_BYTE = 8,
    BITMAP_TOP_BIT_INDEX = 7,
    ICON_RESOURCE_NAME_CAPACITY = 128,
    NC_SCROLL_MAX_BUTTONS = 8,
    TABLE_FULL_LOG_INTERVAL_MS = 5000,
    US_PER_MS = 1000,
};

#define STOCK(n) (STOCK_BASE + (n)) /* GetStockObject(n) */

/* A decorated window's frame around its client area (see client_local() in wm.c). */
#define NC_LEFT   WM_BORDER
#define NC_TOP    WM_TITLE_H
#define NC_RIGHT  WM_BORDER
#define NC_BOTTOM WM_BORDER

typedef struct Msg {
    u64 hwnd, wp, lp;
    u32 msg, time, tid;
    i32 x, y;    /* cursor position when it was queued */
    u8 ch;       /* WM_KEYDOWN: the character TranslateMessage will post */
    u8 hw;       /* from the keyboard or mouse: reading it changes GetKeyState */
    u8 local_hw; /* 1 iff real non-injected hardware input (DISP-2/CAPGPU-4) */
} Msg;

typedef struct Class {
    int used, has_bg, builtin_ctrl;
    u32 style, bg; /* background brush colour, resolved at registration */
    i32 cb_cls_extra, cb_wnd_extra;
    u64 wndproc, hinst, hicon, hcursor, hbr, hiconsm;
    u32 menu_id;
    char menu_name[MENU_RESOURCE_NAME_CAPACITY];
    u64 extra[4];
    char name[256];
} Class;

typedef struct Timer {
    int used;
    u32 tid;
    u64 hwnd, id, proc, due, period; /* microseconds (time_us()) */
} Timer;

typedef struct QuitSlot {
    int used;
    u32 tid, code;
} QuitSlot;

typedef struct ScrollState {
    i32 min, max, pos, page, track_pos;
    int visible;
    int disabled;
} ScrollState;

static inline i32 scroll_max_pos(const ScrollState *scroll_state)
{
    i32 max_pos = scroll_state->max - (scroll_state->page > 1 ? scroll_state->page - 1 : 0);
    return max_pos < scroll_state->min ? scroll_state->min : max_pos;
}
#define EDIT_CAP 16000
typedef struct EditState {
    u32 len, caret, sel_start, sel_end;
    i32 scroll_y, scroll_x;
    int modified, readonly, multiline;
    char buf[EDIT_CAP + 4];
} EditState;
#define LIST_MAX 240
typedef struct ListState {
    u32 count;
    i32 cursel, top_idx;
    char items[LIST_MAX][64];
    u64 data[LIST_MAX];
} ListState;

#define MAX_PROPS 8
typedef struct WinProp {
    int used;
    char key[48];
    u64 val;
} WinProp;

/* The text that a window shows, for PetraUiTreeQuery: what GDI drew and nothing has covered since.
   A program that paints into a bitmap first has a log for that bitmap; BitBlt carries it over. */
typedef struct GdiTextRun {
    Rect r; /* window: client-relative; bitmap: in its pixels */
    char text[111];
    u8 old; /* BeginPaint ran, and nothing was drawn here since */
} GdiTextRun;
#define TEXT_LOG_PAGES 6
#define TEXT_LOG_MAX   ((i32)(TEXT_LOG_PAGES * PAGE_SIZE / sizeof(GdiTextRun)))
typedef struct TextLog {
    GdiTextRun *run; /* pages_alloc, at the first text */
    i32 n;
} TextLog;
#define MAX_BMP_LOG 4 /* back buffers of a process with a log */
typedef struct BmpLog {
    u64 hbmp;
    TextLog log;
} BmpLog;

typedef struct Win {
    int used, destroying, erase, has_bg, msg_only;
    int is_child, visible, disabled, builtin_ctrl;
    int is_dlg, dlg_ended;
    u8 pos_dirty;    /* bit 0: moved, bit 1: resized (pending WM_WINDOWPOSCHANGED) */
    u32 serial, tid; /* serial: recycled slot guard; tid: owning thread */
    u32 style, exstyle, cls_style, bg;
    u64 background_brush;
    u32 btn_check;
    int btn_pressed;
    Window *wm; /* NULL for WS_CHILD or once WM destroyed it */
    Process *owner;
    u64 parent, ctrl_id, hinst;
    u64 menu;
    u64 system_menu;
    i32 menu_bar_hover;
    u8 menu_bar_dirty;
    u64 wndproc, userdata;
    u64 dlg_proc, dlg_user, dlg_msgresult;
    i64 dlg_result;
    u64 wnd_extra[8];
    Rect child_rc;        /* relative to parent's client area */
    Rect invalid;         /* client coordinates; empty = nothing to paint */
    u64 last_lclick_tick; /* for WM_LBUTTONDBLCLK */
    i32 last_lclick_x, last_lclick_y;
    ScrollState sb[2]; /* 0 = SB_HORZ, 1 = SB_VERT */
    void *ctrl_pages;  /* EditState or ListState (pages_alloc) */
    u32 ctrl_npages;
    char class_name[256];
    char text[128];
    WinProp props[MAX_PROPS];
    TextLog text_log;
} Win;

typedef struct DCState {
    u64 pen, brush, font;
    u32 text, bk, text_align, poly_fill_mode;
    int opaque, map_mode;
    i32 rop2;
    i32 x, y;
    i32 vp_ox, vp_oy, vp_ex, vp_ey;
    i32 win_ox, win_oy, win_ex, win_ey;
    int has_user_clip;
    Rect user_clip;
} DCState;

enum { DC_FREE, DC_WINDOW, DC_MEMORY, DC_NULL }; /* DC_NULL: GetDC(NULL), draws nowhere */
typedef struct DC {
    int kind, has_clip, has_user_clip, opaque, in_paint;
    int map_mode, save_depth;
    i32 rop2;
    Win *win;         /* DC_WINDOW */
    u32 win_serial;   /* matches win->serial to guard recycled slots */
    Window *batch_wm; /* BeginPaint batched damage target */
    Rect clip;        /* BeginPaint: the update rectangle */
    Rect user_clip;   /* SelectClipRgn / IntersectClipRect */
    Rect batch_dmg;   /* BeginPaint accumulated damage */
    u32 text, bk, text_align, poly_fill_mode;
    u64 pen, brush, font, bitmap, palette; /* selected handles, resolved when drawing */
    i32 x, y;                              /* current position (logical) */
    i32 vp_ox, vp_oy, vp_ex, vp_ey;
    i32 win_ox, win_oy, win_ex, win_ey;
    DCState saves[MAX_DC_SAVE];
} DC;

enum { GOBJ_FREE, GOBJ_PEN, GOBJ_BRUSH, GOBJ_FONT, GOBJ_BITMAP, GOBJ_RGN, GOBJ_PALETTE };
enum { HATCH_STYLE_NONE = -1 };
typedef struct Obj {
    int type, null, rgn_empty; /* null: PS_NULL pen */
    u32 color;
    i32 width;
    i32 hatch_style; /* HATCH_STYLE_NONE (-1) for solid/pattern, or HS_* (0..5) */
    const Font *font;
    char face[32];
    Surface surf;
    Rect rgn;
    Rect *rgn_rects;   /* NULL for 0- or 1-rect regions; 1 page (256 Rects) for complex */
    u32 rgn_cnt;       /* number of valid rects (0 if empty, 1 if simple, >=2 if complex) */
    u64 dib_uva;       /* CreateDIBSection user-mode pixel buffer */
    u64 dib_view_base; /* non-zero if backed by hSection (UnmapViewOfFile) */
    u64 dib_sec_h;     /* hSection passed to CreateDIBSection */
    u64 dib_bytes;     /* byte size of dib_uva */
    int dib_pin;       /* vm_pin handle (>0 if pinned writable) */
    i32 dib_stride;    /* row stride in bytes */
    u32 dib_sec_off;   /* offset passed to CreateDIBSection */
    u8 dib_top_down;
    u8 dib_bpp; /* 8 or 32 */
    u8 dib_ro;  /* 1 if mapped from read-only hSection */
    u8 source_bit_count;
} Obj;

typedef struct AccelTable {
    int used;
    u32 count;
    u32 page_count;
    WinAccel *entries;
} AccelTable;

typedef struct DwpEntry {
    u64 hwnd;
    u64 insert_after;
    i32 x;
    i32 y;
    i32 width;
    i32 height;
    u32 flags;
} DwpEntry;

typedef struct DwpBatch {
    int used;
    int committing;
    u32 count;
    u32 capacity;
    u32 page_count;
    DwpEntry *entries;
} DwpBatch;

typedef struct IconObj {
    int used;
    int is_icon;
    int shared;
    int has_alpha;
    int monochrome;
    i32 width;
    i32 height;
    i32 hotspot_x;
    i32 hotspot_y;
    u32 resource_id;
    u32 shared_data_size;
    u64 hinst;
    u64 shared_hash_low;
    u64 shared_hash_high;
    char resource_name[ICON_RESOURCE_NAME_CAPACITY];
    Surface color;
    Surface mask;
} IconObj;

typedef struct CaretState {
    int active;
    int hide_count;
    int blink_on;
    int drawn;
    int paint_suspend_depth;
    int is_gray;
    u32 tid;
    u64 hwnd;
    u32 hwnd_serial;
    i32 x;
    i32 y;
    i32 width;
    i32 height;
    u32 blink_ms;
    u64 next_blink_us;
    Surface bitmap;
} CaretState;

typedef struct MouseTrackState {
    u64 hwnd;
    u32 hwnd_serial;
    u32 flags;
    u32 hover_time_ms;
    i32 hover_x;
    i32 hover_y;
    u64 hover_due_us;
    u64 last_hover_hwnd;
} MouseTrackState;

typedef struct TableFullLogState {
    int logged;
    u64 last_tick;
    u32 suppressed;
} TableFullLogState;

typedef struct MenuItemObject {
    u32 type;
    u32 state;
    u32 id;
    u32 text_offset;
    u32 text_length;
    u64 submenu;
    u64 item_data;
    u64 hbmp_checked;
    u64 hbmp_unchecked;
    u64 hbmp_item;
} MenuItemObject;

typedef struct MenuObject {
    int used;
    u32 count;
    u32 capacity;
    u32 page_count;
    u32 style;
    u32 max_height;
    u32 context_help_id;
    u64 hbr_back;
    u64 menu_data;
    MenuItemObject *items;
    u16 *text_pool;
    u32 text_used;
    u32 text_capacity;
    u32 text_pages;
} MenuObject;

typedef struct MenuPopupLevel {
    Window *wm_window;
    u64 hmenu;
    i32 x;
    i32 y;
    i32 width;
    i32 height;
    i32 hover_index;
} MenuPopupLevel;

typedef struct MenuPopupSession {
    int active;
    int opened;
    int done;
    int cancelled;
    int suppress_focus_close;
    int bar_focus_only;
    int bar_active_index;
    int pending_bar_index;
    int pending_bar_activate;
    int pending_open_level;
    int pending_open_item;
    int pending_close_above;
    u32 flags;
    u32 selected_command;
    u64 owner_hwnd;
    u64 bar_menu;
    int depth;
    MenuPopupLevel levels[MENU_POPUP_MAX_DEPTH];
} MenuPopupSession;

typedef struct NcScrollDrag {
    u64 hwnd;
    u32 hwnd_serial;
    int is_vertical;
    i32 grab_offset;
    i32 track_start;
    i32 track_range;
    i32 last_pos;
    u64 swallowed_hwnd[NC_SCROLL_MAX_BUTTONS];
    u32 swallowed_serial[NC_SCROLL_MAX_BUTTONS];
    u8 swallowed_button_mask;
} NcScrollDrag;

typedef struct RawEv {
    u32 seq;
    i32 dx, dy;
    u16 btn_flags;
    u16 btn_data;
} RawEv;

typedef struct GuiProc {
    Process *owner; /* the process this state belongs to */
    Msg q[MAX_MSG]; /* ring: qn messages starting at qhead */
    u32 qhead, qn;
    QuitSlot quits[MAX_QUIT]; /* per-thread PostQuitMessage state */
    u64 key_hwnd;             /* the last WM_KEYDOWN handed out, for TranslateMessage */
    u8 key_vk, key_ch;
    u8 alt_menu_armed;
    u8 f10_menu_armed;
    u64 timer_seq;
    u64 capture_hwnd;
    u64 focus_hwnd;
    u64 cbt_hook_fn;
    u32 cbt_hook_tid;
    u64 clip_uva; /* lazily allocated 64 KB pinned process-heap clipboard block */
    i32 cur_cnt;  /* ShowCursor counter (>= 0 visible) */
    int has_clip;
    int raw_mouse_en;
    u64 raw_mouse_hwnd; /* RAWINPUTDEVICE.hwndTarget (0 = focused window) */
    u32 raw_seq, raw_unread_seq;
    u32 quit_cnt, timer_cnt, child_cnt;
    int any_dirty;                /* at least one window of this process may need WM_PAINT */
    int any_pos_dirty;            /* at least one window has pending WM_WINDOWPOSCHANGED */
    u32 ks_tid[MAX_PROC_THREADS]; /* by thread slot: whose key state ks[] holds (0 = none) */
    u8 ks_full[MAX_PROC_THREADS]; /* ks[] changed as a whole: copy all of it to the TEB */
    u8 ks[MAX_PROC_THREADS]
         [256]; /* the thread's GetKeyboardState bytes, mirrored at TEB_KEY_STATE */
    RawEv raw[MAX_RAW];
    Class classes[MAX_CLASS];
    Timer timers[MAX_TIMER];
    DC dcs[MAX_DC];
    Obj objs[MAX_OBJ];
    char text[1024]; /* DrawText scratch; MessageBox text while it blocks */
    char cap[128];
    BmpLog bmp_log[MAX_BMP_LOG];
    u32 bmp_log_next; /* the one to give up when all are in use */
    AccelTable accel_tables[MAX_ACCEL_TABLES];
    DwpBatch dwp_batches[MAX_DWP_BATCHES];
    IconObj icons[MAX_ICONS];
    MenuObject menus[MAX_MENUS];
    MenuPopupSession menu_session;
    CaretState caret;
    MouseTrackState mouse_track;
    NcScrollDrag nc_scroll_drag;
} GuiProc;

#define uok    w32_uok
#define A32(i) crd((i32)a[i])

/* Queue a message and wake the owner (it sleeps on its GuiProc). Called from
   any thread. Q_MERGE overwrites the newest message if it is the same one for
   the same window (mouse moves, sizes); Q_FRONT jumps the queue. Q_HW added to
   one of them marks keyboard and mouse-button input. 0 = full. */
enum { Q_BACK, Q_FRONT, Q_MERGE, Q_HW = 4, Q_LOCAL = 8 };
#define post_ex(gp, hwnd, msg, wp, lp, ch, how) post_tid(gp, 0, hwnd, msg, wp, lp, ch, how)

/* Where a DC draws right now. Never keep one across user_call/sched_block. */
typedef struct Target {
    Surface s;
    Rect clip;     /* in target surface coordinates */
    Window *wm;    /* window DC: who to tell about changes */
    DC *dc;        /* owning DC (for BeginPaint damage batching) */
    i32 ox, oy;    /* window client (0,0) in target surface coords */
    int bottom_up; /* DIB section with positive biHeight */
    i32 stride;    /* byte stride for 8-bpp DIB targets */
    u8 bpp;        /* 32 (default) or 8 */
} Target;

#define CLIP_MAX_SIZE 65536u

/* gdi32_text.c: r in surface coordinates of t */
void text_log_free(TextLog *l);
void text_log_drop_bitmap(GuiProc *gp, u64 hbmp);
void text_log_erase(DC *dc, const Target *t, Rect r);
void text_log_erase_in(TextLog *l, Rect r);
void text_log_begin_paint(TextLog *l, Rect r); /* BeginPaint: mark runs in r stale */
void text_log_end_paint(TextLog *l, Rect r);   /* EndPaint: drop runs still marked stale */
void text_log_blit(DC *dst, const Target *d, i32 x, i32 y, i32 w, i32 h, const DC *src, i32 sx,
                   i32 sy);
void gdi_fill_brush_rect(const DC *dc, Target *target, Rect destination, u64 brush_handle,
                         u32 fallback_color);

/* user32_window.c */
extern Win g_wins[MAX_GUI_WIN];
extern u32 g_serial;
extern i32 s_xmap[MAX_BITMAP];
GuiProc *gp_get(void);
Win *win_root(const Win *w);
int win_is_descendant(const Win *child, const Win *anc);
int win_visible_tree(const Win *w);
Win *win_in_root(const Win *w, i32 *ox_out, i32 *oy_out, Rect *clip_out);
void win_screen_origin(const Win *w, i32 *ox_out, i32 *oy_out);
Rect win_client_screen_rect(const Win *window);
Win *win_child_at(Win *parent, i32 x, i32 y, i32 *cx_out, i32 *cy_out);
void invalidate(Win *w, Rect r, int erase);
int gp_has_pos_dirty(GuiProc *gp, u32 tid);
int gp_flush_pos(GuiProc *gp);
void win_flush_pos_now(Win *w);
int win_probe_nccalcsize(Win *w);
void win_event(Window *wm, const WmEvent *e);
int key_state_is_down(GuiProc *gui_process, u8 vk);
void accel_cleanup(GuiProc *gui_process);
void dwp_cleanup(GuiProc *gui_process);
void win_destroy(Win *w);
Class *builtin_class_find(const char *name, u64 atom);
Class *class_find_name(GuiProc *gp, const char *name);
void win_resolve_combo(const char *cls_name, u32 style, Class **cls_io, i32 *height_io);
Class *class_find(GuiProc *gp, u64 p, int wide);
void ctrl_init_state(Win *w, const char *init_text);
u64 create_window(u64 *a, int wide);
u64 win_set_text_buf(Win *w, u64 src, int wide);
u64 win_get_text_buf(Win *w, u64 dst, i32 cap, int wide);
char vk_to_ascii_us(u32 vk, int shift);
u64 ToUnicodeEx(u64 *a);
void fill_logfontw(u8 *lf, i32 height, i32 weight);
u64 SystemParametersInfoW(u64 *a);
u64 MsgWaitForMultipleObjectsEx(u64 *a);
u64 GetFocus(u64 *a);
u64 GetForegroundWindow(u64 *a);
u64 SetFocus(u64 *a);
u64 SetCapture(u64 *a);
u64 ReleaseCapture(u64 *a);

/* user32_message.c */
void q_remove(GuiProc *gp, u32 i);
int post_tid(GuiProc *gp, u32 tid, u64 hwnd, u32 msg, u64 wp, u64 lp, u8 ch, int how);
void ks_activate(GuiProc *gp, u32 tid);
int ks_set(const u8 *state);
int msg_next(GuiProc *gp, u64 filter, u32 lo, u32 hi, int remove, Msg *m);
u64 timer_wait(const GuiProc *gp);
u64 TranslateMessage(u64 *a);
u64 dispatch_message(u64 *a, int wide);
u64 PostQuitMessage(u64 *a);
u64 send_message(u64 *a, int wide);
u64 SendMessageA(u64 *a);
u64 SendMessageW(u64 *a);
u64 GetDC(u64 *a);
u64 ReleaseDC(u64 *a);
u64 SetWindowPos(u64 *a);
u64 paint_begin(Win *w, Rect *rc, int *not_erased);
u64 CreateCompatibleDC(u64 *a);
u64 InvalidateRect(u64 *a);
u64 def_window_proc(u64 *a, int wide);
u64 GetSystemMetrics(u64 *a);

/* user32_misc.c */
u16 char_case_u16(u16 c, int up);
u32 win_vk_to_scancode(u32 vk);
void log_table_full(const char *table_name, u32 limit, TableFullLogState *state);
int gui_handle_slot(u64 handle, u64 base, u32 slot_count, u32 *slot_out);

/* user32_resource.c */
int pe_find_rsrc(u64 hinst, u32 type_id, int is_name, const char *name, u32 id, u64 *data_va,
                 u32 *data_sz);
void caret_suspend_for_window(Win *window);
void caret_on_end_paint(Win *window);
void caret_on_scroll_end(Win *window, i32 delta_x, i32 delta_y, Rect scroll_rect);
void caret_on_win_destroy(Win *window);
void caret_cleanup(GuiProc *gui_process);
u64 caret_next_wait_us(const GuiProc *gui_process);
void caret_tick(GuiProc *gui_process);

/* user32_menu.c / user32_menu_ui.c */
MenuObject *menu_get(GuiProc *gui_process, u64 handle);
const u16 *menu_item_text(const MenuObject *menu, const MenuItemObject *item);
void menu_free_items(MenuObject *menu);
int menu_destroy_recursive(GuiProc *gui_process, u64 menu_handle, int depth);
int menu_find_item(GuiProc *gui_process, MenuObject *menu, u32 item_key, int by_position,
                   MenuObject **owner_out, u32 *index_out);
int menu_item_is_separator(const MenuItemObject *item);
int menu_item_is_disabled(const MenuItemObject *item);
void menu_format_label(const u16 *src, char *label_out, usize label_capacity, char *shortcut_out,
                       usize shortcut_capacity, char *mnemonic_out);
i32 menu_bar_height(const Win *window);
u64 menu_load_for_class(u64 hinst, u32 menu_id, const char *menu_name);
int menu_attach_initial(Win *window, u64 explicit_menu, u64 class_hinst, u32 class_menu_id,
                        const char *class_menu_name);
void win_paint_menu_bar(Win *window);
void win_paint_menu_bar_if_dirty(Win *window);
int menu_route_owner_mouse(GuiProc *gui_process, Win *window, const WmEvent *event);
int menu_route_owner_key(GuiProc *gui_process, Win *window, const WmEvent *event);
void menu_on_owner_focus_lost(GuiProc *gui_process, Win *window);
void menu_on_window_detached(Win *window);
int win_menu_bar_mouse_event(GuiProc *gui_process, Win *window, const WmEvent *event);
void win_menu_bar_mouse_leave(Win *window);
void menu_on_bar_click(Win *window, i32 screen_x, i32 screen_y);
void menu_on_syskey(Win *window, u32 key_char);
void menu_on_win_destroy(Win *window);
void menu_cleanup(GuiProc *gui_process);

/* user32_icon.c */
static inline u32 bitmap_pack_rgb(u32 red, u32 green, u32 blue)
{
    return (red << BITMAP_RED_SHIFT) | (green << BITMAP_GREEN_SHIFT) | blue;
}

void icon_cleanup(GuiProc *gui_process);
u64 bitmap_word_stride(i32 width, u32 bit_count);
u8 bitmap_read_bit(const u8 *row, i32 x);
int bitmap_decode_word_row(const u8 *src_row, u32 bit_count, i32 width, u32 *dest_row);
int icon_bitmap_readable(const Obj *bitmap_obj);
u32 icon_read_bitmap_pixel(const Obj *bitmap_obj, i32 x, i32 y);

/* user32_window.c (mouse tracking & non-client scroll bars) */
void mouse_track_on_win_destroy(Win *window);
u64 mouse_track_next_wait_us(const GuiProc *gui_process);
void mouse_track_poll_hover(GuiProc *gui_process);
void win_paint_nc_scrollbars(Win *window);
void win_nc_scroll_on_win_destroy(Win *window);

/* user32_misc.c (scroll bar math shared with non-client scroll bars) */
void scroll_thumb_bounds(const ScrollState *scroll_state, i32 bar_length, i32 *thumb_top_out,
                         i32 *thumb_bottom_out);

/* user32_clipboard.c */
extern u64 s_clip_open_pid;
extern u64 s_clip_owner_hwnd;
extern int s_clip_has_text;
extern u8 s_clip_text[CLIP_MAX_SIZE];
extern u32 s_clip_text_len;

/* user32_controls.c */
extern const u32 g_syscolor[31];
u64 def_dlg_proc_impl(Win *w, u32 msg, u64 wp, u64 lp, int wide);
u64 ctrl_proc(Win *w, int kind, u32 msg, u64 wp, u64 lp, int wide);

/* gdi32_dc.c */
Obj *obj_alloc(int type, u64 *h);
int handle_type(u64 h);
int brush_of(u64 h, u32 *color);
u64 dc_alloc(int kind, Win *w, DC **out);
u64 dc_release(u64 hdc, int memory);
int target_ex(DC *dc, Target *t, int write);
int target(DC *dc, Target *t);
void damage(const Target *t, Rect r);
const Font *pick_font(i32 height, i32 weight, u32 pitch, const char *face);
u64 rgn_alloc_rect(Rect r);
u64 rgn_alloc_rects(const Rect *rs, u32 n);
void rgn_free_buf(Obj *o);
void rgn_set_rect(Obj *o, Rect r);
u32 rgn_rects_of(const Obj *o, const Rect **out);
u32 rgn_type_of(const Obj *o);
u64 GetObjectA(u64 *a);
u64 DeleteObject(u64 *a);
Rect rect_diff_box(Rect a, Rect b);
u64 SelectClipRgn(u64 *a);

/* gdi32_text.c */
u64 text_out_ex(u64 hdc, i32 x, i32 y, u64 p, i32 n, int wide, const Rect *clip_rc, u64 lpDx,
                u32 opts);
u64 text_extent(u64 *a, int wide);
u64 GetTextExtentPoint32A(u64 *a);
u64 GetTextMetricsA(u64 *a);

static inline u64 fail(u32 e)
{
    w32_set_err(e);
    return 0;
}

static inline u32 rgb(u64 c)
{
    return (u32)((c & 0xFF) << 16 | (c & 0xFF00) | (c >> 16 & 0xFF));
} /* COLORREF <-> pixel */

static inline u32 now_ms(void) { return (u32)(g_ticks * 1000 / HZ); }

static inline u64 make_lp(i32 x, i32 y) { return (u64)(u16)x | (u64)(u16)y << 16; }

static inline i32 lparam_x(u64 lparam) { return (i16)(u16)lparam; }

static inline i32 lparam_y(u64 lparam) { return (i16)(u16)(lparam >> LPARAM_HIGH_WORD_SHIFT); }

/* Coordinates from user code are clamped so that no rectangle arithmetic can
   overflow and no primitive loops over billions of clipped-away pixels. */
static inline i32 crd(i32 v) { return v < -MAX_COORD ? -MAX_COORD : v > MAX_COORD ? MAX_COORD : v; }

static inline int get_rect(u64 p, Rect *r)
{
    const i32 *s = (const i32 *)p;

    if (!uok(p, 16, 0)) {
        return 0;
    }

    *r = rect(crd(s[0]), crd(s[1]), crd(s[2]), crd(s[3]));
    return 1;
}

static inline int put_rect(u64 p, Rect r) /* RECT has the layout of Rect */
{
    if (!uok(p, 16, 1)) {
        return 0;
    }

    memcpy((void *)p, &r, 16);
    return 1;
}

static inline Rect sorted(i32 x0, i32 y0, i32 x1, i32 y1)
{
    return rect(x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1, x0 < x1 ? x1 : x0, y0 < y1 ? y1 : y0);
}

/* Call into ring 3. Other threads run meanwhile and the callee may make any
   API call (or exit: then this does not return). */
static inline u64 call_user(u64 fn, u64 a0, u64 a1, u64 a2, u64 a3)
{
    return uok(fn, 1, 0) ? user_call(fn, a0, a1, a2, a3) : 0;
}

static inline GuiProc *gp_cur(void) { return g_proc->gui_state; }

/* Something for the threads of gp to read arrived: wake GetMessage and
   MsgWaitForMultipleObjectsEx waiters. */
static inline void gp_wake(GuiProc *gp)
{
    sched_wake(gp);
    sync_wake_msg_waiters(gp->owner);
}

static inline Msg *q_at(GuiProc *gp, u32 i) { return &gp->q[(gp->qhead + i) % MAX_MSG]; }

static inline void q_drop(GuiProc *gp, u64 hwnd) /* forget everything queued for a window */
{
    for (u32 i = 0; i < gp->qn;) {
        if (q_at(gp, i)->hwnd == hwnd) {
            q_remove(gp, i);
        } else {
            i++;
        }
    }
}

static inline u64 hwnd_of(const Win *w) { return HWND_BASE + 4 * (u64)(w - g_wins); }

static inline Win *win_get(u64 h) /* any process's window */
{
    u64 i = (h - HWND_BASE) / 4;
    if (h < HWND_BASE || (h & 3) || i >= MAX_GUI_WIN || !g_wins[i].used) {
        return NULL;
    }

    return &g_wins[i];
}

static inline Win *dc_win(const DC *dc)
{
    if (!dc || dc->kind != DC_WINDOW || !dc->win || !dc->win->used) {
        return NULL;
    }

    return dc->win->serial == dc->win_serial ? dc->win : NULL;
}

static inline int win_same_family(const Process *caller, const Process *owner)
{
    if (!caller || !owner) {
        return 0;
    }

    if (caller == owner) {
        return 1;
    }

    if (owner->trust_caps != 0) {
        return 0;
    }

    if (caller->tx_id != owner->tx_id) {
        return 0;
    }

    return caller->parent_pid != 0 && caller->parent_pid == owner->pid;
}

static inline Win *win_mine(u64 h) /* sets the error */
{
    Win *w = win_get(h);
    if (w && w->owner == g_proc) {
        return w;
    }

    w32_set_err(ERROR_INVALID_WINDOW_HANDLE);
    return NULL;
}

static inline Win *win_drawable(u64 h) /* mine or direct child (e.g. GPU process) */
{
    Win *w = win_get(h);
    if (w && win_same_family(g_proc, w->owner)) {
        return w;
    }

    w32_set_err(ERROR_INVALID_WINDOW_HANDLE);
    return NULL;
}

static inline Win *win_is_live(Win *w)
{
    if (!w) {
        return NULL;
    }

    if (w->is_child) {
        return win_root(w) ? w : (Win *)fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    if (!w->wm) {
        return (Win *)fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    return w;
}

static inline Win *win_live(u64 h) /* mine, and still on the screen */
{
    return win_is_live(win_mine(h));
}

static inline Win *win_live_query(u64 h) /* any live window (same sandbox), read-only */
{
    Win *w = win_get(h);
    if (!w) {
        w32_set_err(ERROR_INVALID_WINDOW_HANDLE);
        return NULL;
    }

    if (w->owner != g_proc && g_proc && g_proc->tx_id &&
        (!w->owner || w->owner->tx_id != g_proc->tx_id)) {
        w32_set_err(ERROR_INVALID_WINDOW_HANDLE);
        return NULL;
    }

    return win_is_live(w);
}

static inline Rect win_full_rect(const Win *window) /* inner rect before non-client scroll bars */
{
    if (window->is_child) {
        return rect(0, 0, window->child_rc.x1 - window->child_rc.x0,
                    window->child_rc.y1 - window->child_rc.y0);
    }

    Rect client_area = {0, 0, 0, 0};

    if (window->wm) {
        client_area = wm_client_rect(window->wm);
    }

    i32 height = (client_area.y1 - client_area.y0) - menu_bar_height(window);
    return rect(0, 0, client_area.x1 - client_area.x0, height > 0 ? height : 0);
}

static inline int win_has_nc_vscroll(const Win *window)
{
    if (!window || window->builtin_ctrl != CTRL_NONE || !(window->style & WS_VSCROLL) ||
        !window->sb[SB_VERT].visible) {
        return 0;
    }

    Rect full = win_full_rect(window);
    return (full.x1 - full.x0) > SCROLLBAR_DEFAULT_THICKNESS;
}

static inline int win_has_nc_hscroll(const Win *window)
{
    if (!window || window->builtin_ctrl != CTRL_NONE || !(window->style & WS_HSCROLL) ||
        !window->sb[SB_HORZ].visible) {
        return 0;
    }

    Rect full = win_full_rect(window);
    return (full.y1 - full.y0) > SCROLLBAR_DEFAULT_THICKNESS;
}

static inline Rect win_client(const Win *window) /* client coordinates: (0, 0, width, height) */
{
    Rect full = win_full_rect(window);
    i32 width = full.x1 - full.x0;
    i32 height = full.y1 - full.y0;

    if (win_has_nc_vscroll(window)) {
        width -= SCROLLBAR_DEFAULT_THICKNESS;
    }

    if (win_has_nc_hscroll(window)) {
        height -= SCROLLBAR_DEFAULT_THICKNESS;
    }

    return rect(0, 0, width > 0 ? width : 0, height > 0 ? height : 0);
}

static inline u64 win_call_proc(Win *w, u32 msg, u64 wp, u64 lp, int wide)
{
    if (!w || !w->used) {
        return 0;
    }

    if (IS_BUILTIN_PROC(w->wndproc)) {
        return ctrl_proc(w, (int)(w->wndproc - BUILTIN_PROC_BASE), msg, wp, lp, wide);
    }

    return call_user(w->wndproc, hwnd_of(w), msg, wp, lp);
}

static inline void win_mark_dirty(Win *w)
{
    GuiProc *gp = (w && w->owner) ? w->owner->gui_state : NULL;
    if (!gp) {
        return;
    }

    gp->any_dirty = 1;
    gp_wake(gp);
}

static inline int needs_paint(Win *w)
{
    if (rect_empty(w->invalid)) {
        return 0;
    }

    w->invalid = rect_and(w->invalid, win_client(w)); /* it may have shrunk (or gone) */
    return !rect_empty(w->invalid) && win_visible_tree(w);
}

static inline int decorated(u32 style)
{
    return !(style & WS_POPUP) || (style & WS_CAPTION) == WS_CAPTION;
}

static inline Obj *obj_get(u64 h, int type) /* type 0 = any */
{
    GuiProc *gp = gp_cur();

    u64 i = (h - HOBJ_BASE) / 4;
    if (!gp || h < HOBJ_BASE || (h & 3) || i >= MAX_OBJ || !gp->objs[i].type) {
        return NULL;
    }

    return !type || gp->objs[i].type == type ? &gp->objs[i] : NULL;
}

static inline int pen_of(u64 h, u32 *color, i32 *width) /* 0 = PS_NULL */
{
    Obj *o = obj_get(h, GOBJ_PEN);
    *color = o ? o->color : h == STOCK(WHITE_PEN) ? 0xFFFFFF : 0;
    *width = o ? o->width : 1;
    return o ? !o->null : h != STOCK(NULL_PEN);
}

static inline const Font *font_of(u64 h)
{
    Obj *o = obj_get(h, GOBJ_FONT);
    return o ? o->font : &font_mono;
}

static inline DC *dc_get(u64 h)
{
    GuiProc *gp = gp_cur();

    u64 i = (h - HDC_BASE) / 4;
    if (!gp || h < HDC_BASE || (h & 3) || i >= MAX_DC || !gp->dcs[i].kind) {
        return NULL;
    }

    return &gp->dcs[i];
}

static inline i32 dc_lp2dp_x(const DC *dc, i32 x)
{
    if (dc->map_mode == MM_TEXT || !dc->win_ex) {
        return crd(x - dc->win_ox + dc->vp_ox);
    }

    return crd((i32)((i64)(x - dc->win_ox) * dc->vp_ex / dc->win_ex) + dc->vp_ox);
}

static inline i32 dc_lp2dp_y(const DC *dc, i32 y)
{
    if (dc->map_mode == MM_TEXT || !dc->win_ey) {
        return crd(y - dc->win_oy + dc->vp_oy);
    }

    return crd((i32)((i64)(y - dc->win_oy) * dc->vp_ey / dc->win_ey) + dc->vp_oy);
}

static inline Rect dc_rect_lp2dp(const DC *dc, Rect r)
{
    return sorted(dc_lp2dp_x(dc, r.x0), dc_lp2dp_y(dc, r.y0), dc_lp2dp_x(dc, r.x1),
                  dc_lp2dp_y(dc, r.y1));
}

static inline i32 tx_of(const DC *dc, const Target *t, i32 x) { return t->ox + dc_lp2dp_x(dc, x); }

static inline i32 ty_of(const DC *dc, const Target *t, i32 y) { return t->oy + dc_lp2dp_y(dc, y); }

static inline Rect trect_of(const DC *dc, const Target *t, Rect r)
{
    return rect_move(dc_rect_lp2dp(dc, r), t->ox, t->oy);
}

static inline Rect flip_bu_rect(const Target *t, Rect r)
{
    if (!t->bottom_up) {
        return r;
    }

    return rect(r.x0, t->s.h - r.y1, r.x1, t->s.h - r.y0);
}

static inline DC *draw_dc(u64 hdc, Target *t) /* the DC, if there is something to draw on */
{
    DC *dc = dc_get(hdc);
    return dc && target(dc, t) ? dc : NULL;
}

static inline DC *read_dc(u64 hdc, Target *t) /* the DC, as a read-only source */
{
    DC *dc = dc_get(hdc);
    return dc && target_ex(dc, t, 0) ? dc : NULL;
}

static inline int win_is_combo_class(const Win *w)
{
    return !kstricmp(w->class_name, "COMBOBOX") || !kstricmp(w->class_name, "ComboBoxEx32");
}

static inline int win_is_password_edit(const Win *w)
{
    return w != NULL && w->builtin_ctrl == CTRL_EDIT && !win_is_combo_class(w) &&
           (w->style & ES_PASSWORD) != 0;
}

static inline u64 win_get_text_len(Win *w)
{
    if (w->builtin_ctrl == CTRL_EDIT && w->ctrl_pages) {
        return ((const EditState *)w->ctrl_pages)->len;
    }

    if (w->builtin_ctrl == CTRL_LISTBOX && w->ctrl_pages && win_is_combo_class(w)) {
        const ListState *ls = (const ListState *)w->ctrl_pages;
        if (ls->cursel >= 0 && (u32)ls->cursel < ls->count) {
            return kstrlen(ls->items[ls->cursel]);
        }
    }

    return kstrlen(w->wm ? w->wm->title : w->text);
}

static inline u64 set_window_text(u64 *a, int wide)
{
    Win *w = win_live(a[0]);
    if (!w) {
        return 0;
    }

    return win_set_text_buf(w, a[1], wide);
}

/* The focused window as an HWND: any gui32 window, or only one of this process. */
static inline u64 focus_hwnd(int mine)
{
    Window *m = wm_focused();
    Win *w = m && m->handler == win_event ? m->user : NULL;
    return w && w->used && w->wm == m && (!mine || w->owner == g_proc) ? hwnd_of(w) : 0;
}

static inline i32 font_weight_of(const Font *f)
{
    if (f == &font_bold || f == &font_ui_bold || f == &font_ui_lg) {
        return FW_SEMIBOLD;
    }

    if (f == &font_ui_sm) {
        return FW_MEDIUM;
    }

    return FW_NORMAL;
}

static inline u8 rgb_luma(u32 c)
{
    return (
        u8)((((c >> 16) & 0xFFu) * 77u + ((c >> 8) & 0xFFu) * 150u + (c & 0xFFu) * 29u + 128u) >>
            8);
}

static inline u32 u32_to_f32_bits_gui(u32 v)
{
    if (!v) {
        return 0;
    }

    u32 exp = 127 + 31;
    while ((v & 0x80000000u) == 0) {
        v <<= 1;
        exp--;
    }
    return (exp << 23) | ((v >> 8) & 0x7FFFFFu);
}

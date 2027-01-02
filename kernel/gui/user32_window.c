/* user32_window.c -- user32.dll: window table, classes, creation, window state.
 *
 * Known gaps:
 *   - Common-control classes (COMBOBOX, ComboBoxEx32, SysListView32,
 *     SysTreeView32, ToolbarWindow32, ReBarWindow32, msctls_statusbar32,
 *     msctls_progress32, SysHeader32, SysTabControl32, tooltips_class32,
 *     RichEdit20A/W, RICHEDIT50W) alias the closest built-in control so
 *     CreateWindowEx succeeds, but full comctl32 LVM_*, TVM_*, TB_*, PBM_*,
 *     TCM_*, TTM_*, and EM_EX* messages are not yet implemented.
 *   - Per-window extra storage (`Win.wnd_extra`) is fixed at 8 slots (offsets
 *     0..28 for 32-bit WoW64 windows, 0..56 for 64-bit windows); larger
 *     cbWndExtra offsets fail with ERROR_INVALID_INDEX.
 *   - TrackMouseEvent with TME_NONCLIENT is not implemented and fails with
 *     ERROR_CALL_NOT_IMPLEMENTED.
 *   - Non-client scroll bars (WS_VSCROLL / WS_HSCROLL) do not auto-repeat while an arrow
 *     button is held, and built-in controls (EDIT, LISTBOX, COMBOBOX) do not yet paint or
 *     handle non-client scroll bars.
 */
#include "gui32_int.h"
#include "gpudev.h"

#define ERROR_CANNOT_FIND_WND_CLASS 1407
#define ERROR_CLASS_ALREADY_EXISTS  1410

#define WM_CREATE       0x001
#define WM_DESTROY      0x002
#define WM_ACTIVATE     0x006
#define WM_SETFOCUS     0x007
#define WM_KILLFOCUS    0x008
#define WM_NCDESTROY    0x082
#define WM_MOUSEWHEEL   0x20A
#define WS_THICKFRAME   0x00040000u
#define CW_USEDEFAULT   ((i32)0x80000000)
#define BUILTIN_PROC(k) (BUILTIN_PROC_BASE + (u64)(k))

#define EDIT_PAGES 4

#define LIST_PAGES 5
typedef char chk_list_state_pages[sizeof(ListState) <= LIST_PAGES * PAGE_SIZE ? 1 : -1];
#define GP_PAGES ((sizeof(GuiProc) + PAGE_SIZE - 1) / PAGE_SIZE)

Win g_wins[MAX_GUI_WIN];
u32 g_serial;
i32 s_xmap[MAX_BITMAP]; /* StretchBlt / dib_draw precomputed source X map */

/* ------------------------------------------------------------ helpers */

GuiProc *gp_get(void)
{
    if (!g_proc->gui_state) {
        GuiProc *gp = pages_alloc(GP_PAGES, 1);
        if (gp) {
            gp->owner = g_proc;
        }

        g_proc->gui_state = gp;
    }

    return g_proc->gui_state;
}

#define post(gp, hwnd, msg, wp, lp) post_tid(gp, 0, hwnd, msg, wp, lp, 0, Q_BACK)

/* ------------------------------------------------------------ windows */

/* Walk up WS_CHILD parents to the owning top-level window (with a WM surface). */
Win *win_root(const Win *w)
{
    const Win *cur = w;
    for (int depth = 0; cur && depth < 16; depth++) {
        if (!cur->is_child) {
            return (cur->used && cur->wm) ? (Win *)cur : NULL;
        }

        cur = win_get(cur->parent);
    }
    return NULL;
}

int win_is_descendant(const Win *child, const Win *anc)
{
    if (!child || !anc) {
        return 0;
    }

    const Win *cur = child;
    for (int depth = 0; cur && depth < 16; depth++) {
        if (!cur->is_child) {
            return 0;
        }

        cur = win_get(cur->parent);
        if (cur == anc) {
            return 1;
        }
    }
    return 0;
}

int win_visible_tree(const Win *w)
{
    const Win *cur = w;
    for (int depth = 0; cur && depth < 16; depth++) {
        if (!cur->is_child) {
            return cur->used && cur->wm && cur->wm->visible && !cur->wm->minimized;
        }

        if (!cur->visible) {
            return 0;
        }

        cur = win_get(cur->parent);
    }
    return 0;
}

/* Compute child origin in root client coordinates, and clipped rect inside root client. */
Win *win_in_root(const Win *w, i32 *ox_out, i32 *oy_out, Rect *clip_out)
{
    const Win *chain[16];
    int n = 0;
    const Win *cur = w;
    while (cur && n < 16) {
        chain[n++] = cur;

        if (!cur->is_child) {
            break;
        }

        cur = win_get(cur->parent);
    }

    if (!n || chain[n - 1]->is_child || !chain[n - 1]->used || !chain[n - 1]->wm) {
        return NULL;
    }

    Win *root = (Win *)chain[n - 1];
    i32 origin_x = 0;
    i32 origin_y = menu_bar_height(root);
    Rect clip_rect = rect_move(win_client(root), origin_x, origin_y);
    for (int i = n - 2; i >= 0; i--) {
        const Win *c = chain[i];
        Rect client = win_client(c);
        origin_x += c->child_rc.x0;
        origin_y += c->child_rc.y0;
        Rect client_rect = rect(origin_x, origin_y, origin_x + (client.x1 - client.x0),
                                origin_y + (client.y1 - client.y0));
        clip_rect = rect_and(clip_rect, client_rect);
    }

    if (ox_out) {
        *ox_out = origin_x;
    }

    if (oy_out) {
        *oy_out = origin_y;
    }

    if (clip_out) {
        *clip_out = clip_rect;
    }

    return root;
}

int gui32_proc_focused(void) { return g_proc && focus_hwnd(1) != 0; }

void gui32_disarm_menu_keys(struct Process *owner)
{
    if (!owner || !owner->gui_state) {
        return;
    }

    GuiProc *gui_process = owner->gui_state;
    gui_process->alt_menu_armed = 0;
    gui_process->f10_menu_armed = 0;
}

static void menu_track_arming_key(GuiProc *gui_process, const WmEvent *event)
{
    if (!gui_process || !event->down) {
        return;
    }

    if (event->vk == VK_MENU && !(event->mods & (MOD_CTRL | MOD_SHIFT | MOD_WIN))) {
        if (!event->repeat) {
            gui_process->alt_menu_armed = 1;
        }

        gui_process->f10_menu_armed = 0;
        return;
    }

    gui_process->alt_menu_armed = 0;

    if (event->vk != VK_F10) {
        gui_process->f10_menu_armed = 0;
    }
}

int gui32_hwnd_target(u64 hwnd, Window **out_wm, i32 *out_ox, i32 *out_oy, Rect *out_clip)
{
    Win *w = win_get(hwnd);
    if (!w || !w->used || !win_same_family(g_proc, w->owner)) {
        return 0;
    }

    Win *root = win_in_root(w, out_ox, out_oy, out_clip);
    if (!root || !root->wm || !win_same_family(g_proc, root->owner)) {
        return 0;
    }

    if (out_wm) {
        *out_wm = root->wm;
    }

    return 1;
}

void win_screen_origin(const Win *w, i32 *ox_out, i32 *oy_out)
{
    if (!w) {
        *ox_out = 0;
        *oy_out = 0;
        return;
    }

    i32 ox = 0, oy = 0;

    Win *root = win_in_root(w, &ox, &oy, NULL);
    if (!root || !root->wm) {
        *ox_out = 0;
        *oy_out = 0;
        return;
    }

    Rect c = wm_client_rect(root->wm);
    *ox_out = c.x0 + ox;
    *oy_out = c.y0 + oy;
}

Rect win_client_screen_rect(const Win *window)
{
    i32 origin_x = 0;
    i32 origin_y = 0;
    win_screen_origin(window, &origin_x, &origin_y);
    return rect_move(win_client(window), origin_x, origin_y);
}

/* Find deepest visible, enabled child window under parent client coordinates (x, y). */
Win *win_child_at(Win *parent, i32 x, i32 y, i32 *cx_out, i32 *cy_out)
{
    Win *cur = parent;
    i32 cx = x, cy = y;

    GuiProc *gp = parent->owner ? parent->owner->gui_state : NULL;
    if (!gp || !gp->child_cnt) {
        if (cx_out) {
            *cx_out = cx;
        }

        if (cy_out) {
            *cy_out = cy;
        }

        return cur;
    }

    for (int depth = 0; depth < 16; depth++) {
        if (!rect_has(win_client(cur), cx, cy)) {
            break;
        }

        u64 ph = hwnd_of(cur);
        Win *hit = NULL;
        /* Search backwards so higher-z (later-created) children win on overlap. */
        for (int i = MAX_GUI_WIN - 1; i >= 0; i--) {
            Win *c = &g_wins[i];
            if (!c->used || !c->is_child || c->owner != cur->owner || c->parent != ph ||
                !c->visible) {
                continue;
            }

            if (rect_has(c->child_rc, cx, cy)) {
                /* Groupbox is transparent to clicks inside its interior. */
                if (c->builtin_ctrl == CTRL_BUTTON && (c->style & 0xFu) == 7u) {
                    continue;
                }

                hit = c;
                break;
            }
        }

        if (!hit) {
            break;
        }

        if (hit->disabled) {
            break;
        }

        cx -= hit->child_rc.x0;
        cy -= hit->child_rc.y0;
        cur = hit;
    }

    if (cx_out) {
        *cx_out = cx;
    }

    if (cy_out) {
        *cy_out = cy;
    }

    return cur;
}

static void invalidate_children(Win *parent, Rect pr, int erase, int depth)
{
    if (depth >= 16) {
        return;
    }

    GuiProc *gp = parent->owner ? parent->owner->gui_state : NULL;
    if (!gp || !gp->child_cnt) {
        return;
    }

    u64 ph = hwnd_of(parent);
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        Win *c = &g_wins[i];
        if (!c->used || !c->is_child || c->owner != parent->owner || c->parent != ph ||
            !c->visible) {
            continue;
        }

        Rect ov = rect_and(pr, c->child_rc);
        if (rect_empty(ov)) {
            continue;
        }

        Rect lr = rect_move(ov, -c->child_rc.x0, -c->child_rc.y0);
        c->invalid = rect_or(c->invalid, rect_and(lr, win_client(c)));

        if (erase) {
            c->erase = 1;
        }

        invalidate_children(c, lr, erase, depth + 1);
    }
}

void invalidate(Win *w, Rect r, int erase)
{
    Rect cr = rect_and(r, win_client(w));
    w->invalid = rect_or(w->invalid, cr);

    if (erase) {
        w->erase = 1;
    }

    if (!rect_empty(cr)) {
        invalidate_children(w, cr, erase, 0);
    }

    if (w->owner && w->owner->gui_state) {
        if (!rect_empty(w->invalid)) {
            ((GuiProc *)w->owner->gui_state)->any_dirty = 1;
        }

        gp_wake(w->owner->gui_state);
    }
}

enum {
    NC_SCROLL_TRACK_COLOR = 0xE6E9EFu,
    NC_SCROLL_BORDER_COLOR = 0xACB0BEu,
    NC_SCROLL_ARROW_COLOR = 0x4C4F69u,
    NC_SCROLL_THUMB_COLOR = 0x9CA0B0u,
    NC_SCROLL_THUMB_DISABLED = 0xCCD0DAu,
    NC_SCROLL_ARROW_HALF = 3,
    NC_SCROLL_THUMB_INSET = 2,
    HOVER_MOVE_SLOP_PX = 2,
    DOUBLE_CLICK_SLOP_PX = 4,
    SCANCODE_LOW_BYTE_MASK = 0xFFu,
    SCANCODE_PREFIX_MASK = 0xFF00u,
    SCANCODE_EXTENDED_PREFIX = 0xE000u,
};

enum {
    NC_ARROW_UP = 0,
    NC_ARROW_DOWN = 1,
    NC_ARROW_LEFT = 2,
    NC_ARROW_RIGHT = 3,
};

static void nc_scroll_draw_arrow(Surface *surface, const Rect *clip, Rect button_rect,
                                 int direction)
{
    i32 center_x = (button_rect.x0 + button_rect.x1) / 2;
    i32 center_y = (button_rect.y0 + button_rect.y1) / 2;

    for (i32 step = 0; step <= NC_SCROLL_ARROW_HALF; step++) {
        Rect span;

        if (direction == NC_ARROW_UP) {
            span = rect(center_x - step, center_y - NC_SCROLL_ARROW_HALF / 2 + step,
                        center_x + step + 1, center_y - NC_SCROLL_ARROW_HALF / 2 + step + 1);
        } else if (direction == NC_ARROW_DOWN) {
            span = rect(center_x - step, center_y + NC_SCROLL_ARROW_HALF / 2 + 1 - step,
                        center_x + step + 1, center_y + NC_SCROLL_ARROW_HALF / 2 + 2 - step);
        } else if (direction == NC_ARROW_LEFT) {
            span = rect(center_x - NC_SCROLL_ARROW_HALF / 2 + step, center_y - step,
                        center_x - NC_SCROLL_ARROW_HALF / 2 + step + 1, center_y + step + 1);
        } else {
            span = rect(center_x + NC_SCROLL_ARROW_HALF / 2 + 1 - step, center_y - step,
                        center_x + NC_SCROLL_ARROW_HALF / 2 + 2 - step, center_y + step + 1);
        }

        gfx_fill(surface, clip, span, NC_SCROLL_ARROW_COLOR);
    }
}

static Win *nc_scroll_find_surface(Win *window, i32 *origin_x_out, i32 *origin_y_out,
                                   Rect *clip_out, Surface *surface_out)
{
    i32 origin_x = 0;
    i32 origin_y = 0;
    Rect clip_rect;
    Win *root = NULL;

    if (window->is_child) {
        Win *parent = win_get(window->parent);

        if (!parent) {
            return NULL;
        }

        root = win_in_root(parent, &origin_x, &origin_y, &clip_rect);

        if (!root || !root->wm) {
            return NULL;
        }

        origin_x += window->child_rc.x0;
        origin_y += window->child_rc.y0;
        Rect child_bounds =
            rect(origin_x, origin_y, origin_x + (window->child_rc.x1 - window->child_rc.x0),
                 origin_y + (window->child_rc.y1 - window->child_rc.y0));
        clip_rect = rect_and(clip_rect, child_bounds);
    } else {
        root = window;

        if (!root->wm) {
            return NULL;
        }

        origin_y = menu_bar_height(root);
        clip_rect = rect_move(win_full_rect(root), 0, origin_y);
    }

    Surface surface = wm_client(root->wm);

    if (!surface.px || surface.w <= 0 || surface.h <= 0) {
        return NULL;
    }

    clip_rect = rect_and(clip_rect, rect(0, 0, surface.w, surface.h));

    if (rect_empty(clip_rect)) {
        return NULL;
    }

    *origin_x_out = origin_x;
    *origin_y_out = origin_y;
    *clip_out = clip_rect;
    *surface_out = surface;
    return root;
}

static void nc_scroll_draw_bar(Window *wm_window, Surface *surface, const Rect *clip_rect, Rect bar,
                               const ScrollState *scroll_state, int is_vertical)
{
    i32 bar_length = is_vertical ? (bar.y1 - bar.y0) : (bar.x1 - bar.x0);
    gfx_fill(surface, clip_rect, bar, NC_SCROLL_TRACK_COLOR);
    gfx_frame(surface, clip_rect, bar, NC_SCROLL_BORDER_COLOR);

    if (bar_length >= 2 * SCROLLBAR_DEFAULT_THICKNESS) {
        Rect start_button =
            is_vertical ? rect(bar.x0, bar.y0, bar.x1, bar.y0 + SCROLLBAR_DEFAULT_THICKNESS)
                        : rect(bar.x0, bar.y0, bar.x0 + SCROLLBAR_DEFAULT_THICKNESS, bar.y1);
        Rect end_button = is_vertical
                              ? rect(bar.x0, bar.y1 - SCROLLBAR_DEFAULT_THICKNESS, bar.x1, bar.y1)
                              : rect(bar.x1 - SCROLLBAR_DEFAULT_THICKNESS, bar.y0, bar.x1, bar.y1);
        gfx_frame(surface, clip_rect, start_button, NC_SCROLL_BORDER_COLOR);
        gfx_frame(surface, clip_rect, end_button, NC_SCROLL_BORDER_COLOR);
        nc_scroll_draw_arrow(surface, clip_rect, start_button,
                             is_vertical ? NC_ARROW_UP : NC_ARROW_LEFT);
        nc_scroll_draw_arrow(surface, clip_rect, end_button,
                             is_vertical ? NC_ARROW_DOWN : NC_ARROW_RIGHT);

        i32 thumb_start = 0;
        i32 thumb_end = 0;
        scroll_thumb_bounds(scroll_state, bar_length, &thumb_start, &thumb_end);
        Rect thumb = is_vertical ? rect(bar.x0 + NC_SCROLL_THUMB_INSET, bar.y0 + thumb_start,
                                        bar.x1 - NC_SCROLL_THUMB_INSET, bar.y0 + thumb_end)
                                 : rect(bar.x0 + thumb_start, bar.y0 + NC_SCROLL_THUMB_INSET,
                                        bar.x0 + thumb_end, bar.y1 - NC_SCROLL_THUMB_INSET);
        u32 thumb_color = scroll_state->disabled ? NC_SCROLL_THUMB_DISABLED : NC_SCROLL_THUMB_COLOR;
        gfx_fill(surface, clip_rect, thumb, thumb_color);
    }

    wm_damage(wm_window, rect_and(bar, *clip_rect));
}

void win_paint_nc_scrollbars(Win *window)
{
    if (!window || !window->used || !win_visible_tree(window)) {
        return;
    }

    int has_vertical = win_has_nc_vscroll(window);
    int has_horizontal = win_has_nc_hscroll(window);

    if (!has_vertical && !has_horizontal) {
        return;
    }

    i32 origin_x = 0;
    i32 origin_y = 0;
    Rect clip_rect;
    Surface surface;
    Win *root = nc_scroll_find_surface(window, &origin_x, &origin_y, &clip_rect, &surface);

    if (!root) {
        return;
    }

    Rect full = win_full_rect(window);
    Rect client = win_client(window);
    i32 client_width = client.x1 - client.x0;
    i32 client_height = client.y1 - client.y0;
    i32 full_width = full.x1 - full.x0;
    i32 full_height = full.y1 - full.y0;

    if (has_vertical && client_height > 0) {
        Rect bar = rect(origin_x + client_width, origin_y, origin_x + full_width,
                        origin_y + client_height);
        nc_scroll_draw_bar(root->wm, &surface, &clip_rect, bar, &window->sb[SB_VERT], 1);
    }

    if (has_horizontal && client_width > 0) {
        Rect bar = rect(origin_x, origin_y + client_height, origin_x + client_width,
                        origin_y + full_height);
        nc_scroll_draw_bar(root->wm, &surface, &clip_rect, bar, &window->sb[SB_HORZ], 0);
    }

    if (has_vertical && has_horizontal) {
        Rect corner = rect(origin_x + client_width, origin_y + client_height, origin_x + full_width,
                           origin_y + full_height);
        gfx_fill(&surface, &clip_rect, corner, g_syscolor[COLOR_BTNFACE]);
        wm_damage(root->wm, rect_and(corner, clip_rect));
    }
}

static u8 nc_scroll_button_bit(int button)
{
    if (button < 0 || button >= NC_SCROLL_MAX_BUTTONS) {
        return 0u;
    }

    return (u8)(1u << button);
}

static void nc_scroll_record_swallowed(NcScrollDrag *drag, const Win *target, int button)
{
    u8 bit = nc_scroll_button_bit(button);

    if (bit == 0u) {
        return;
    }

    drag->swallowed_hwnd[button] = hwnd_of(target);
    drag->swallowed_serial[button] = target->serial;
    drag->swallowed_button_mask |= bit;
}

static void nc_scroll_clear_swallowed(NcScrollDrag *drag, int button)
{
    u8 bit = nc_scroll_button_bit(button);

    if (bit == 0u) {
        return;
    }

    drag->swallowed_button_mask &= (u8)~bit;
    drag->swallowed_hwnd[button] = 0;
    drag->swallowed_serial[button] = 0;
}

void win_nc_scroll_on_win_destroy(Win *window)
{
    if (!window || !window->owner || !window->owner->gui_state) {
        return;
    }

    GuiProc *gui_process = window->owner->gui_state;
    u64 destroyed_hwnd = hwnd_of(window);

    if (gui_process->nc_scroll_drag.hwnd == destroyed_hwnd) {
        gui_process->nc_scroll_drag.hwnd = 0;
        wm_clear_app_capture(window->owner);
    }

    for (int button = 0; button < NC_SCROLL_MAX_BUTTONS; button++) {
        u8 bit = nc_scroll_button_bit(button);

        if ((gui_process->nc_scroll_drag.swallowed_button_mask & bit) != 0u &&
            gui_process->nc_scroll_drag.swallowed_hwnd[button] == destroyed_hwnd &&
            gui_process->nc_scroll_drag.swallowed_serial[button] == window->serial) {
            nc_scroll_clear_swallowed(&gui_process->nc_scroll_drag, button);
        }
    }
}

static void nc_scroll_post_command(GuiProc *gui_process, u64 target_hwnd, u32 scroll_msg,
                                   u64 scroll_wparam)
{
    post(gui_process, target_hwnd, scroll_msg, scroll_wparam, 0);
    post(gui_process, target_hwnd, scroll_msg, SB_ENDSCROLL, 0);
}

static int nc_scroll_handle_drag(GuiProc *gui_process, Win *top_window, const WmEvent *event)
{
    NcScrollDrag *drag = &gui_process->nc_scroll_drag;
    Win *drag_window = win_get(drag->hwnd);

    if (!drag_window || !drag_window->used || drag_window->serial != drag->hwnd_serial ||
        drag_window->owner != top_window->owner) {
        drag->hwnd = 0;
        wm_clear_app_capture(top_window->owner);
        return 0;
    }

    i32 top_origin_x = 0;
    i32 top_origin_y = 0;
    i32 drag_origin_x = 0;
    i32 drag_origin_y = 0;
    win_screen_origin(top_window, &top_origin_x, &top_origin_y);
    win_screen_origin(drag_window, &drag_origin_x, &drag_origin_y);
    i32 local_x = event->x + top_origin_x - drag_origin_x;
    i32 local_y = event->y + top_origin_y - drag_origin_y;
    ScrollState *scroll_state = &drag_window->sb[drag->is_vertical ? SB_VERT : SB_HORZ];
    u32 scroll_msg = drag->is_vertical ? WM_VSCROLL : WM_HSCROLL;

    if (event->type == WE_MOUSE_MOVE) {
        i32 coordinate = drag->is_vertical ? local_y : local_x;
        i32 max_pos = scroll_max_pos(scroll_state);
        i32 span = max_pos - scroll_state->min;
        i32 new_pos = scroll_state->min;

        if (span > 0 && drag->track_range > 0) {
            i32 offset = coordinate - drag->grab_offset - drag->track_start;

            if (offset < 0) {
                offset = 0;
            }

            if (offset > drag->track_range) {
                offset = drag->track_range;
            }

            new_pos = scroll_state->min + (i32)((i64)offset * span / drag->track_range);
        }

        scroll_state->track_pos = new_pos;
        drag->last_pos = new_pos;
        post_ex(gui_process, drag->hwnd, scroll_msg, (u64)SB_THUMBTRACK | ((u64)(u16)new_pos << 16),
                0, 0, Q_MERGE);
        return 1;
    }

    if (event->type == WE_MOUSE_DOWN) {
        nc_scroll_record_swallowed(drag, drag_window, event->button);
        return 1;
    }

    if (event->type == WE_MOUSE_UP && event->button == MOUSE_BUTTON_LEFT) {
        u64 target_hwnd = drag->hwnd;
        i32 final_pos = drag->last_pos;
        drag->hwnd = 0;
        wm_clear_app_capture(top_window->owner);
        nc_scroll_post_command(gui_process, target_hwnd, scroll_msg,
                               (u64)SB_THUMBPOSITION | ((u64)(u16)final_pos << 16));
        return 1;
    }

    if (event->type == WE_MOUSE_UP) {
        nc_scroll_clear_swallowed(drag, event->button);
        return 1;
    }

    return 1;
}

enum {
    NC_SCROLL_HIT_NONE = 0,
    NC_SCROLL_HIT_VERTICAL = 1,
    NC_SCROLL_HIT_HORIZONTAL = 2,
    NC_SCROLL_HIT_CORNER = 3,
};

static int nc_scroll_handle_release(NcScrollDrag *drag, int button)
{
    u8 bit = nc_scroll_button_bit(button);

    if (bit != 0u && (drag->swallowed_button_mask & bit) != 0u) {
        nc_scroll_clear_swallowed(drag, button);
        return 1;
    }

    return 0;
}

static int nc_scroll_hit_test(const Win *target, i32 target_x, i32 target_y, Rect *client_out)
{
    Rect client = win_client(target);
    Rect full = win_full_rect(target);
    *client_out = client;

    int has_vertical = win_has_nc_vscroll(target);
    int has_horizontal = win_has_nc_hscroll(target);

    if (has_vertical && target_x >= client.x1 && target_x < full.x1 && target_y >= 0 &&
        target_y < client.y1) {
        return NC_SCROLL_HIT_VERTICAL;
    }

    if (has_horizontal && target_y >= client.y1 && target_y < full.y1 && target_x >= 0 &&
        target_x < client.x1) {
        return NC_SCROLL_HIT_HORIZONTAL;
    }

    if (has_vertical && has_horizontal && target_x >= client.x1 && target_x < full.x1 &&
        target_y >= client.y1 && target_y < full.y1) {
        return NC_SCROLL_HIT_CORNER;
    }

    return NC_SCROLL_HIT_NONE;
}

static int win_nc_scroll_mouse_event(GuiProc *gui_process, Win *top_window, const WmEvent *event,
                                     Win *target, i32 target_x, i32 target_y)
{
    if (!gui_process) {
        return 0;
    }

    NcScrollDrag *drag = &gui_process->nc_scroll_drag;

    if (drag->hwnd != 0) {
        return nc_scroll_handle_drag(gui_process, top_window, event);
    }

    if (event->type == WE_MOUSE_UP) {
        return nc_scroll_handle_release(drag, event->button);
    }

    if (event->type != WE_MOUSE_DOWN || gui_process->capture_hwnd != 0) {
        return 0;
    }

    Rect client;
    int hit = nc_scroll_hit_test(target, target_x, target_y, &client);

    if (hit == NC_SCROLL_HIT_NONE) {
        return 0;
    }

    if (event->button != MOUSE_BUTTON_LEFT || hit == NC_SCROLL_HIT_CORNER) {
        nc_scroll_record_swallowed(drag, target, event->button);
        return 1;
    }

    int is_vertical = (hit == NC_SCROLL_HIT_VERTICAL);
    i32 bar_length = is_vertical ? client.y1 : client.x1;
    i32 coordinate = is_vertical ? target_y : target_x;
    ScrollState *scroll_state = &target->sb[is_vertical ? SB_VERT : SB_HORZ];

    if (scroll_state->disabled) {
        nc_scroll_record_swallowed(drag, target, event->button);
        return 1;
    }

    u64 target_hwnd = hwnd_of(target);
    u32 scroll_msg = is_vertical ? WM_VSCROLL : WM_HSCROLL;
    i32 thumb_top = 0;
    i32 thumb_bottom = 0;
    scroll_thumb_bounds(scroll_state, bar_length, &thumb_top, &thumb_bottom);

    if (coordinate < SCROLLBAR_DEFAULT_THICKNESS) {
        nc_scroll_record_swallowed(drag, target, event->button);
        nc_scroll_post_command(gui_process, target_hwnd, scroll_msg, SB_LINEUP);
    } else if (coordinate >= bar_length - SCROLLBAR_DEFAULT_THICKNESS) {
        nc_scroll_record_swallowed(drag, target, event->button);
        nc_scroll_post_command(gui_process, target_hwnd, scroll_msg, SB_LINEDOWN);
    } else if (coordinate < thumb_top) {
        nc_scroll_record_swallowed(drag, target, event->button);
        nc_scroll_post_command(gui_process, target_hwnd, scroll_msg, SB_PAGEUP);
    } else if (coordinate >= thumb_bottom) {
        nc_scroll_record_swallowed(drag, target, event->button);
        nc_scroll_post_command(gui_process, target_hwnd, scroll_msg, SB_PAGEDOWN);
    } else {
        i32 track_length = bar_length - 2 * SCROLLBAR_DEFAULT_THICKNESS;
        i32 thumb_length = thumb_bottom - thumb_top;
        drag->hwnd = target_hwnd;
        drag->hwnd_serial = target->serial;
        drag->is_vertical = is_vertical;
        drag->grab_offset = coordinate - thumb_top;
        drag->track_start = SCROLLBAR_DEFAULT_THICKNESS;
        drag->track_range = track_length > thumb_length ? (track_length - thumb_length) : 0;
        drag->last_pos = scroll_state->pos;
        scroll_state->track_pos = scroll_state->pos;
        wm_set_app_capture(top_window->wm);
    }

    return 1;
}

static void mouse_track_reset(MouseTrackState *track)
{
    track->hwnd = 0;
    track->flags = 0;
    track->hover_due_us = 0;
}

static void mouse_track_emit_leave(GuiProc *gui_process)
{
    MouseTrackState *track = &gui_process->mouse_track;
    u64 left_hwnd = track->hwnd;
    u32 had_leave = track->flags & TME_LEAVE;
    track->flags &= ~(TME_LEAVE | TME_HOVER);
    track->hover_due_us = 0;

    if (track->flags == 0) {
        track->hwnd = 0;
    }

    if (had_leave) {
        post(gui_process, left_hwnd, WM_MOUSELEAVE, 0, 0);
    }
}

static void mouse_track_on_move(GuiProc *gui_process, u64 target_hwnd, i32 client_x, i32 client_y)
{
    if (!gui_process) {
        return;
    }

    MouseTrackState *track = &gui_process->mouse_track;
    track->last_hover_hwnd = target_hwnd;

    if (track->hwnd == 0) {
        return;
    }

    if (track->hwnd != target_hwnd) {
        mouse_track_emit_leave(gui_process);
        return;
    }

    if (track->flags & TME_HOVER) {
        i32 moved_x = client_x - track->hover_x;
        i32 moved_y = client_y - track->hover_y;

        if (moved_x < -HOVER_MOVE_SLOP_PX || moved_x > HOVER_MOVE_SLOP_PX ||
            moved_y < -HOVER_MOVE_SLOP_PX || moved_y > HOVER_MOVE_SLOP_PX ||
            track->hover_due_us == 0) {
            track->hover_x = client_x;
            track->hover_y = client_y;
            track->hover_due_us = time_us() + (u64)track->hover_time_ms * (u64)US_PER_MS;
        }
    }
}

static void mouse_track_on_leave(GuiProc *gui_process, Win *top_window)
{
    if (!gui_process) {
        return;
    }

    MouseTrackState *track = &gui_process->mouse_track;
    track->last_hover_hwnd = 0;

    if (track->hwnd == 0) {
        return;
    }

    Win *tracked = win_get(track->hwnd);

    if (tracked && tracked != top_window && !win_is_descendant(tracked, top_window)) {
        return;
    }

    mouse_track_emit_leave(gui_process);
}

void mouse_track_on_win_destroy(Win *window)
{
    if (!window || !window->owner || !window->owner->gui_state) {
        return;
    }

    GuiProc *gui_process = window->owner->gui_state;
    u64 hwnd = hwnd_of(window);

    if (gui_process->mouse_track.hwnd == hwnd) {
        mouse_track_reset(&gui_process->mouse_track);
    }

    if (gui_process->mouse_track.last_hover_hwnd == hwnd) {
        gui_process->mouse_track.last_hover_hwnd = 0;
    }
}

u64 mouse_track_next_wait_us(const GuiProc *gui_process)
{
    if (!gui_process) {
        return 0;
    }

    const MouseTrackState *track = &gui_process->mouse_track;

    if (track->hwnd == 0 || !(track->flags & TME_HOVER) || track->hover_due_us == 0) {
        return 0;
    }

    u64 now = time_us();
    return track->hover_due_us > now ? (track->hover_due_us - now) : 1u;
}

static u64 mouse_track_modifier_flags(void)
{
    u64 flags = 0u;

    if (g_keydown[VK_LBUTTON]) {
        flags |= MK_LBUTTON;
    }

    if (g_keydown[VK_RBUTTON]) {
        flags |= MK_RBUTTON;
    }

    if (g_keydown[VK_MBUTTON]) {
        flags |= MK_MBUTTON;
    }

    if (g_keydown[VK_SHIFT]) {
        flags |= MK_SHIFT;
    }

    if (g_keydown[VK_CONTROL]) {
        flags |= MK_CONTROL;
    }

    return flags;
}

void mouse_track_poll_hover(GuiProc *gui_process)
{
    if (!gui_process) {
        return;
    }

    MouseTrackState *track = &gui_process->mouse_track;

    if (track->hwnd == 0 || !(track->flags & TME_HOVER) || track->hover_due_us == 0) {
        return;
    }

    if (time_us() < track->hover_due_us) {
        return;
    }

    u64 hover_hwnd = track->hwnd;
    i32 hover_x = track->hover_x;
    i32 hover_y = track->hover_y;
    track->flags &= ~TME_HOVER;
    track->hover_due_us = 0;

    if (track->flags == 0) {
        track->hwnd = 0;
    }

    post(gui_process, hover_hwnd, WM_MOUSEHOVER, mouse_track_modifier_flags(),
         make_lp(hover_x, hover_y));
}

/* The window manager's events for a window. Runs in the window manager's
   thread or inside a wm_* call of any thread: queue and wake, nothing else. */
void win_event(Window *wm, const WmEvent *e)
{
    Win *w = wm->user;
    if (!w || !w->used || w->wm != wm) {
        return;
    }

    GuiProc *gp = w->owner->gui_state;
    u64 h = hwnd_of(w);
    u64 mk = (e->buttons & (MK_LBUTTON | MK_RBUTTON)) | (e->buttons & 4) << 2 |
             (g_keydown[VK_SHIFT] ? MK_SHIFT : 0) | (g_keydown[VK_CONTROL] ? MK_CONTROL : 0);
    switch (e->type) {
    case WE_MOUSE_MOVE:
    case WE_MOUSE_DOWN:
    case WE_MOUSE_UP: {
        Win *tgt = w;
        i32 bar_height = menu_bar_height(w);
        i32 client_y = e->y - bar_height;
        i32 target_x = e->x;
        i32 target_y = client_y;

        Win *cap = (gp && gp->capture_hwnd) ? win_get(gp->capture_hwnd) : NULL;
        int captured = (cap && cap->used && cap->owner == w->owner);

        if (e->type == WE_MOUSE_DOWN) {
            gui32_disarm_menu_keys(w->owner);
        }

        if (!captured && menu_route_owner_mouse(gp, w, e)) {
            break;
        }

        if (!captured && win_menu_bar_mouse_event(gp, w, e)) {
            if (e->type == WE_MOUSE_MOVE) {
                mouse_track_on_move(gp, 0u, e->x, client_y);
            }

            break;
        }

        if (captured) {
            i32 wx = 0, wy = 0, cx = 0, cy = 0;
            win_screen_origin(w, &wx, &wy);
            win_screen_origin(cap, &cx, &cy);
            tgt = cap;
            target_x = e->x + wx - cx;
            target_y = client_y + wy - cy;
        } else {
            tgt = win_child_at(w, e->x, client_y, &target_x, &target_y);
        }

        if (win_nc_scroll_mouse_event(gp, w, e, tgt, target_x, target_y)) {
            break;
        }

        u64 target_hwnd = hwnd_of(tgt);
        u64 target_pos = make_lp(target_x, target_y);
        int hw_fl = Q_BACK | Q_HW | (e->injected ? 0 : Q_LOCAL);

        if (e->type == WE_MOUSE_MOVE) {
            Rect target_client = win_client(tgt);
            int in_client = rect_has(target_client, target_x, target_y);

            if (!captured && !in_client) {
                mouse_track_on_move(gp, 0u, target_x, target_y);
                break;
            }

            if (!captured) {
                mouse_track_on_move(gp, target_hwnd, target_x, target_y);
            }

            post_ex(gp, target_hwnd, WM_MOUSEMOVE, mk, target_pos, 0, Q_MERGE);
        } else if (e->type == WE_MOUSE_DOWN) {
            int want_dbl = (tgt->cls_style & CS_DBLCLKS) ||
                           (!tgt->is_child && tgt == w && (!gp || !gp->capture_hwnd) && tgt->wm &&
                            (tgt->wm->flags & WF_CUSTOM_FRAME));
            if (e->button == 0 && want_dbl && tgt->last_lclick_tick &&
                (g_ticks - tgt->last_lclick_tick) * 1000 / HZ <= 500 &&
                (target_x - tgt->last_lclick_x) >= -DOUBLE_CLICK_SLOP_PX &&
                (target_x - tgt->last_lclick_x) <= DOUBLE_CLICK_SLOP_PX &&
                (target_y - tgt->last_lclick_y) >= -DOUBLE_CLICK_SLOP_PX &&
                (target_y - tgt->last_lclick_y) <= DOUBLE_CLICK_SLOP_PX) {
                tgt->last_lclick_tick = 0;
                post_ex(gp, target_hwnd, WM_LBUTTONDBLCLK, mk, target_pos, 0, hw_fl);
            } else {
                if (e->button == 0 && want_dbl) {
                    tgt->last_lclick_tick = g_ticks ? g_ticks : 1;
                    tgt->last_lclick_x = target_x;
                    tgt->last_lclick_y = target_y;
                }

                post_ex(gp, target_hwnd,
                        e->button == 1   ? WM_RBUTTONDOWN
                        : e->button == 2 ? WM_MBUTTONDOWN
                                         : WM_LBUTTONDOWN,
                        mk, target_pos, 0, hw_fl);
            }
        } else {
            post_ex(gp, target_hwnd,
                    (e->button == 1   ? WM_RBUTTONDOWN
                     : e->button == 2 ? WM_MBUTTONDOWN
                                      : WM_LBUTTONDOWN) +
                        1,
                    mk, target_pos, 0, hw_fl);
        }

        break;
    }
    case WE_MOUSE_LEAVE:
        win_menu_bar_mouse_leave(w);
        mouse_track_on_leave(gp, w);
        break;
    case WE_MOUSE_WHEEL: { /* the one mouse message with screen coordinates */
        Rect c = wm_client_rect(wm);
        i32 bar_height = menu_bar_height(w);
        i32 target_x = 0;
        i32 target_y = 0;
        Win *target = win_child_at(w, e->x, e->y - bar_height, &target_x, &target_y);
        post(gp, hwnd_of(target), WM_MOUSEWHEEL, mk | (u64)(u16)(e->button * WHEEL_DELTA) << 16,
             make_lp(c.x0 + e->x, c.y0 + e->y));
        break;
    }
    case WE_KEY: {
        if (menu_route_owner_key(gp, w, e)) {
            break;
        }

        menu_track_arming_key(gp, e);

        int alt_release_armed = (!e->down && e->vk == VK_MENU && gp && gp->alt_menu_armed);
        int is_sys_key =
            ((e->mods & (MOD_ALT | MOD_CTRL)) == MOD_ALT) || e->vk == VK_F10 || alt_release_armed;
        u32 system_key_offset = is_sys_key ? WM_SYSKEYDOWN - WM_KEYDOWN : 0u;
        u64 kh = h;

        if (gp && gp->focus_hwnd) {
            Win *fw = win_get(gp->focus_hwnd);
            if (fw && fw->used && !fw->disabled && fw->owner == w->owner &&
                win_is_descendant(fw, w)) {
                kh = gp->focus_hwnd;
            }
        }

        u32 sc = win_vk_to_scancode(e->vk);
        u64 key_lparam =
            1ull | ((u64)(sc & SCANCODE_LOW_BYTE_MASK) << LPARAM_HIGH_WORD_SHIFT) |
            (((sc & SCANCODE_PREFIX_MASK) == SCANCODE_EXTENDED_PREFIX)
                 ? ((u64)KF_EXTENDED << LPARAM_HIGH_WORD_SHIFT)
                 : 0ull) |
            ((e->mods & MOD_ALT) ? ((u64)KF_ALTDOWN << LPARAM_HIGH_WORD_SHIFT) : 0ull) |
            ((!e->down || e->repeat) ? ((u64)KF_REPEAT << LPARAM_HIGH_WORD_SHIFT) : 0ull) |
            (e->down ? 0ull : ((u64)KF_UP << LPARAM_HIGH_WORD_SHIFT));
        u8 ch = e->down ? e->ch : 0;

        if (e->down && e->vk == 0x0D && !(e->mods & (MOD_ALT | MOD_WIN))) {
            ch = (e->mods & MOD_CTRL) ? '\n' : '\r';
        }

        post_ex(gp, kh, (e->down ? WM_KEYDOWN : WM_KEYUP) + system_key_offset, e->vk, key_lparam,
                ch, Q_BACK | Q_HW | (e->injected ? 0 : Q_LOCAL));
        break;
    }
    case WE_FOCUS:
        if (!e->down) {
            gui32_disarm_menu_keys(w->owner);
            menu_on_owner_focus_lost(gp, w);
        }

        post(gp, h, WM_ACTIVATE, e->down, 0);

        if (gp && e->down) {
            gp->any_dirty = 1; /* restoring a minimized window may expose pending invalidation */
            ks_activate(gp, w->tid);

            Win *fw = gp->focus_hwnd ? win_get(gp->focus_hwnd) : NULL;
            if (!fw || !fw->used || (fw != w && !win_is_descendant(fw, w))) {
                gp->focus_hwnd = h;
            }

            post(gp, gp->focus_hwnd, WM_SETFOCUS, 0, 0);
        } else {
            u64 kf = (gp && gp->focus_hwnd) ? gp->focus_hwnd : h;
            post(gp, kf, WM_KILLFOCUS, 0, 0);
        }

        break;
    case WE_MOVE:
        w->pos_dirty |= 1u;

        if (gp) {
            gp->any_pos_dirty = 1;
            gp_wake(gp);
        }

        break;
    case WE_RESIZE: /* the surface is new: everything must be painted again */
        w->invalid = win_client(w);
        w->erase = 1;
        invalidate_children(w, w->invalid, 1, 0);
        w->menu_bar_dirty = 1;
        win_paint_menu_bar(w);
        w->pos_dirty |= (u8)(2u | (e->buttons ? 1u : 0u));

        if (gp) {
            gp->any_dirty = 1;
            gp->any_pos_dirty = 1;
            gp_wake(gp);
        }

        break;
    case WE_CLOSE: {  /* asked again before it answered, or not listening */
        int hung = 0; /* at all: it hangs, and the user wants it gone */
        for (u32 i = 0; gp && i < gp->qn; i++) {
            if (q_at(gp, i)->hwnd == h && q_at(gp, i)->msg == WM_CLOSE) {
                hung = 1;
            }
        }

        if (hung || !post(gp, h, WM_CLOSE, 0, 0)) {
            proc_kill(w->owner, 1);
        }

        break;
    }
    case WE_RAW_MOUSE:
        if (gp && gp->raw_mouse_en && (e->x || e->y || e->buttons)) {
            u64 target = h;
            u32 tid = w->tid;

            if (gp->raw_mouse_hwnd) {
                Win *rw = win_get(gp->raw_mouse_hwnd);
                if (rw && rw->used && rw->owner == w->owner) {
                    target = gp->raw_mouse_hwnd;
                    tid = rw->tid;
                }
            }

            if (!e->buttons && gp->raw_unread_seq) {
                RawEv *re = &gp->raw[gp->raw_unread_seq % MAX_RAW];
                if (re->seq == gp->raw_unread_seq && !re->btn_flags) {
                    re->dx += e->x;
                    re->dy += e->y;
                    break;
                }
            }

            u32 seq = ++gp->raw_seq;
            RawEv *re = &gp->raw[seq % MAX_RAW];
            re->seq = seq;
            re->dx = e->x;
            re->dy = e->y;
            re->btn_flags = (u16)e->buttons;
            re->btn_data = (u16)e->button;
            gp->raw_unread_seq = e->buttons ? 0 : seq;
            post_tid(gp, tid, target, WM_INPUT, RIM_INPUT, 0x70000ull + (u64)seq, 0, Q_BACK);
        }

        break;
    case WE_DESTROY: w->wm = NULL; break;
    case WE_CAPTURE_LOST:
        if (gp && gp->capture_hwnd) {
            u64 old = gp->capture_hwnd;
            gp->capture_hwnd = 0;
            post(gp, old, WM_CAPTURECHANGED, 0, 0);
        }

        break;
    case WE_CANCEL_MODE: post(gp, h, WM_CANCELMODE, 0, 0); break;
    }
}

/* Free a window without telling its window procedure. Also used at process
   exit, so it must not block or call user code. */
static void win_free(Win *w)
{
    GuiProc *gp = w->owner ? w->owner->gui_state : NULL;
    u64 h = hwnd_of(w);

    if (w->ctrl_pages) {
        pages_free(w->ctrl_pages, w->ctrl_npages);
        w->ctrl_pages = NULL;
        w->ctrl_npages = 0;
    }

    text_log_free(&w->text_log);

    if (w->wm) {
        wm_destroy(w->wm); /* win_event(WE_DESTROY) clears w->wm */
    }

    w->wm = NULL;

    if (w->is_child && gp && gp->child_cnt) {
        gp->child_cnt--;
    }

    w->used = 0;

    if (s_clip_owner_hwnd == h) {
        s_clip_owner_hwnd = 0;
    }

    if (!gp) {
        return;
    }

    if (gp->focus_hwnd == h) {
        gp->focus_hwnd = 0;
    }

    if (gp->raw_mouse_hwnd == h) {
        gp->raw_mouse_hwnd = 0;
    }

    if (gp->capture_hwnd == h) {
        gp->capture_hwnd = 0;
        wm_clear_app_capture(w->owner);
    }

    caret_on_win_destroy(w);
    mouse_track_on_win_destroy(w);
    win_nc_scroll_on_win_destroy(w);
    menu_on_win_destroy(w);

    q_drop(gp, h);
    for (int i = 0; i < MAX_TIMER; i++) {
        if (gp->timers[i].used && gp->timers[i].hwnd == h) {
            gp->timers[i].used = 0;

            if (gp->timer_cnt) {
                gp->timer_cnt--;
            }
        }
    }
    for (int i = 0; i < MAX_DC; i++) {
        if (gp->dcs[i].kind == DC_WINDOW && gp->dcs[i].win == w) {
            gp->dcs[i].kind = DC_FREE;
        }
    }
}

void win_destroy(Win *w)
{
    u64 h = hwnd_of(w);
    u32 serial = w->serial;

    if (w->destroying) {
        return; /* DestroyWindow from inside WM_DESTROY */
    }

    w->destroying = 1;

    if (w->wm) {
        wm_show(w->wm, 0);
    }

    if (w->is_child && w->visible) {
        Win *par = win_get(w->parent);
        w->visible = 0;

        if (par && par->used) {
            invalidate(par, w->child_rc, 1);
        }
    }

    /* Destroy children first. */
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        if (g_wins[i].used && g_wins[i].is_child && g_wins[i].owner == w->owner &&
            g_wins[i].parent == h) {
            win_destroy(&g_wins[i]);
        }
    }

    if (w->used && w->serial == serial) {
        win_call_proc(w, WM_DESTROY, 0, 0, 1);
    }

    if (w->used && w->serial == serial) {
        win_call_proc(w, WM_NCDESTROY, 0, 0, 1);
    }

    if (w->used && w->serial == serial) {
        win_free(w);
    }
}

void gui_proc_exit(struct Process *p)
{
    GuiProc *gp = p->gui_state;

    if (s_clip_open_pid == p->pid) {
        s_clip_open_pid = 0;
    }

    for (int i = 0; i < MAX_GUI_WIN; i++) {
        if (g_wins[i].used && g_wins[i].owner == p) {
            win_free(&g_wins[i]);
        }
    }
    wm_clear_app_capture(p);
    desktop_proc_exit(p); /* clean up any modal dialog slots owned by p */
    wm_destroy_owned(p);  /* remaining windows owned by p */

    if (!gp) {
        return;
    }

    if (gp->cur_cnt < 0) {
        wm_set_cursor_visible(1);
    }

    if (gp->has_clip) {
        wm_set_clip(NULL);
    }

    for (int i = 0; i < MAX_OBJ; i++) {
        if (gp->objs[i].type == GOBJ_BITMAP) {
            if (gp->objs[i].dib_pin > 0) {
                vm_unpin(gp->objs[i].dib_pin);
                gp->objs[i].dib_pin = 0;
            }

            if (!gp->objs[i].dib_uva) {
                gfx_free(&gp->objs[i].surf);
            }
        } else if (gp->objs[i].type == GOBJ_RGN) {
            rgn_free_buf(&gp->objs[i]);
        }
    }
    for (int i = 0; i < MAX_BMP_LOG; i++) {
        text_log_free(&gp->bmp_log[i].log);
    }
    accel_cleanup(gp);
    dwp_cleanup(gp);
    caret_cleanup(gp);
    icon_cleanup(gp);
    menu_cleanup(gp);
    p->gui_state = NULL;
    pages_free(gp, GP_PAGES);
}

/* ------------------------------------------------- classes and creation */
static Class s_builtin_cls[CTRL_DIALOG];

Class *builtin_class_find(const char *name, u64 atom)
{
    static int init;

    if (!init) {
        static const char *const names[CTRL_DIALOG] = {"STATIC",  "BUTTON",    "EDIT",
                                                       "LISTBOX", "SCROLLBAR", "#32770"};
        for (int i = 0; i < CTRL_DIALOG; i++) {
            Class *c = &s_builtin_cls[i];
            c->used = 1;
            c->builtin_ctrl = i + 1;
            c->style = (i + 1 == CTRL_LISTBOX) ? CS_DBLCLKS : 0;
            c->wndproc = BUILTIN_PROC(i + 1);
            c->has_bg = 1;
            c->bg = (i + 1 == CTRL_EDIT || i + 1 == CTRL_LISTBOX) ? 0xFFFFFF
                                                                  : g_syscolor[COLOR_BTNFACE];
            c->hcursor = H_CURSOR;
            kstrlcpy(c->name, names[i], sizeof c->name);
        }
        init = 1;
    }

    if (atom == WC_DIALOG) {
        return &s_builtin_cls[CTRL_DIALOG - 1];
    }

    if (!name) {
        return NULL;
    }

    for (int i = 0; i < CTRL_DIALOG; i++) {
        if (!kstricmp(s_builtin_cls[i].name, name)) {
            return &s_builtin_cls[i];
        }
    }

    /* Common-control and standard aliases backed by the closest built-in control. */
    static const struct {
        const char *alias;
        int ctrl;
    } aliases[] = {
        {"COMBOBOX", CTRL_LISTBOX},          {"ComboBoxEx32", CTRL_LISTBOX},
        {"SysListView32", CTRL_LISTBOX},     {"SysTreeView32", CTRL_LISTBOX},
        {"ToolbarWindow32", CTRL_STATIC},    {"ReBarWindow32", CTRL_STATIC},
        {"msctls_statusbar32", CTRL_STATIC}, {"msctls_progress32", CTRL_STATIC},
        {"SysHeader32", CTRL_STATIC},        {"SysTabControl32", CTRL_STATIC},
        {"tooltips_class32", CTRL_STATIC},   {"RichEdit20A", CTRL_EDIT},
        {"RichEdit20W", CTRL_EDIT},          {"RICHEDIT50W", CTRL_EDIT},
    };
    for (usize i = 0; i < ARRAY_LEN(aliases); i++) {
        if (!kstricmp(aliases[i].alias, name)) {
            return &s_builtin_cls[aliases[i].ctrl - 1];
        }
    }

    return NULL;
}

enum {
    /* Vertical border and padding added to one text row for a collapsed combo box. */
    COMBO_COLLAPSED_PAD_Y = 8,
};

void win_resolve_combo(const char *cls_name, u32 style, Class **cls_io, i32 *height_io)
{
    if (!cls_io || !*cls_io || !(*cls_io)->builtin_ctrl || !cls_name ||
        (kstricmp(cls_name, "COMBOBOX") != 0 && kstricmp(cls_name, "ComboBoxEx32") != 0)) {
        return;
    }

    if ((style & CBS_TYPEMASK) != CBS_DROPDOWNLIST) {
        Class *edit_cls = builtin_class_find("EDIT", 0);
        if (edit_cls) {
            *cls_io = edit_cls;
        }
    }

    i32 collapsed_height = font_mono.height + COMBO_COLLAPSED_PAD_Y;

    if ((style & CBS_TYPEMASK) != CBS_SIMPLE && height_io && *height_io > collapsed_height) {
        *height_io = collapsed_height;
    }
}

Class *class_find_name(GuiProc *gp, const char *name)
{
    if (!name) {
        return NULL;
    }

    for (int i = 0; gp && i < MAX_CLASS; i++) {
        if (gp->classes[i].used && !kstricmp(gp->classes[i].name, name)) {
            return &gp->classes[i];
        }
    }

    return builtin_class_find(name, 0);
}

Class *class_find(GuiProc *gp, u64 p, int wide) /* p: name or atom */
{
    char name[256];

    if (p < 0x10000) {
        u64 i = p - ATOM_BASE;
        if (gp && p >= ATOM_BASE && i < MAX_CLASS && gp->classes[i].used) {
            return &gp->classes[i];
        }

        return builtin_class_find(NULL, p);
    }

    if (w32_ucopy(p, wide, name, sizeof name) < 0) {
        return NULL;
    }

    return class_find_name(gp, name);
}

/* WNDCLASS (72 bytes) and WNDCLASSEX (80) have the same layout from offset 8:
   lpfnWndProc 8, cbClsExtra 16, cbWndExtra 20, hInstance 24, hIcon 32,
   hCursor 40, hbrBackground 48, lpszMenuName 56, lpszClassName 64, [hIconSm 72]. */
static u64 register_class(u64 p, u64 size, int wide)
{
    GuiProc *gp = gp_get();
    u64 f[10];
    char name[256];

    if (!gp) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (!uok(p, size, 0)) {
        return fail(ERROR_NOACCESS);
    }

    memset(f, 0, sizeof f);
    memcpy(f, (const void *)p, size > sizeof f ? sizeof f : size);

    if (f[8] < 0x10000 || w32_ucopy(f[8], wide, name, sizeof name) < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    for (int i = 0; i < MAX_CLASS; i++) {
        if (gp->classes[i].used && !kstricmp(gp->classes[i].name, name)) {
            return fail(ERROR_CLASS_ALREADY_EXISTS);
        }
    }
    for (int i = 0; i < MAX_CLASS; i++) {
        Class *c = &gp->classes[i];
        if (c->used) {
            continue;
        }

        memset(c, 0, sizeof *c);
        c->used = 1;
        limit_used(g_proc, LIM_CLASSES, (u32)i + 1, MAX_CLASS);
        c->style = size >= sizeof(WinWndClassEx) ? (u32)(f[0] >> 32) : (u32)f[0];
        c->wndproc = f[1];
        c->cb_cls_extra = (i32)(u32)f[2];
        c->cb_wnd_extra = (i32)(u32)(f[2] >> 32);
        c->hinst = f[3];
        c->hicon = f[4];
        c->hcursor = f[5];
        c->hbr = f[6];
        c->hiconsm = size >= sizeof(WinWndClassEx) ? f[9] : 0;

        const WinWndClassEx *class_info = (const WinWndClassEx *)f;

        if (class_info->menu_name != 0u) {
            if (IS_INTRESOURCE(class_info->menu_name)) {
                c->menu_id = (u32)class_info->menu_name;
            } else {
                w32_ucopy(class_info->menu_name, wide, c->menu_name, sizeof c->menu_name);
            }
        }

        c->has_bg = brush_of(f[6], &c->bg);
        kstrlcpy(c->name, name, sizeof c->name);
        return ATOM_BASE + (u64)i;
    }
    limit_full(g_proc, LIM_CLASSES, MAX_CLASS);
    return fail(ERROR_NOT_ENOUGH_MEMORY);
}

u64 RegisterClassA(u64 *a) { return register_class(a[0], sizeof(WinWndClass), 0); }

u64 RegisterClassW(u64 *a) { return register_class(a[0], sizeof(WinWndClass), 1); }

u64 RegisterClassExA(u64 *a) { return register_class(a[0], sizeof(WinWndClassEx), 0); }

u64 RegisterClassExW(u64 *a) { return register_class(a[0], sizeof(WinWndClassEx), 1); }

void ctrl_init_state(Win *w, const char *init_text)
{
    if (w->builtin_ctrl == CTRL_EDIT) {
        w->ctrl_pages = pages_alloc(EDIT_PAGES, 1);
        if (w->ctrl_pages) {
            w->ctrl_npages = EDIT_PAGES;
            EditState *es = (EditState *)w->ctrl_pages;
            int is_combo = win_is_combo_class(w);
            es->multiline = !is_combo && (w->style & ES_MULTILINE) != 0;
            es->readonly = !is_combo && (w->style & ES_READONLY) != 0;

            if (init_text && init_text[0]) {
                es->len = (u32)kstrlcpy(es->buf, init_text, EDIT_CAP + 1);
                es->caret = es->sel_start = es->sel_end = es->len;
            }
        }
    } else if (w->builtin_ctrl == CTRL_LISTBOX) {
        w->ctrl_pages = pages_alloc(LIST_PAGES, 1);
        if (w->ctrl_pages) {
            w->ctrl_npages = LIST_PAGES;
            ListState *ls = (ListState *)w->ctrl_pages;
            ls->cursel = -1;
        }
    }
}

static u32 win_wm_flags(const Win *w)
{
    if (w->msg_only) {
        return WF_NOFOCUS | WF_NOLIST;
    }

    int decor = decorated(w->style);
    u32 f = 0;

    if (decor) {
        f |= WF_DECOR | ((w->style & WS_THICKFRAME) ? WF_RESIZE : 0);
    }

    if ((w->exstyle & WS_EX_TOPMOST) || (!decor && (w->exstyle & WS_EX_TOOLWINDOW))) {
        f |= WF_TOPMOST;
    }

    if (w->exstyle & WS_EX_NOACTIVATE) {
        f |= WF_NOFOCUS;
    }

    if (!(w->exstyle & WS_EX_APPWINDOW) && ((w->exstyle & WS_EX_TOOLWINDOW) || w->parent != 0)) {
        f |= WF_NOLIST;
    }

    return f;
}

static void win_send_pos_changed(Win *w, int move, int size)
{
    if (!w || !w->used || w->is_child || !w->wm || (!move && !size)) {
        return;
    }

    if (w->owner != g_proc || IS_BUILTIN_PROC(w->wndproc)) {
        return;
    }

    Window *m = w->wm;
    u64 old_rsp = g_thread->user_rsp, wp = (old_rsp - 128 - 48) & ~15ull;

    if (IS_WOW64) {
        if (uok(wp, sizeof(WinWindowPos32), 1)) {
            WinWindowPos32 *d = (WinWindowPos32 *)wp;
            d->hwnd = (u32)hwnd_of(w);
            d->hwnd_insert_after = 0;
            d->x = m->r.x0;
            d->y = m->r.y0;
            d->cx = m->r.x1 - m->r.x0;
            d->cy = m->r.y1 - m->r.y0;
            d->flags = (move ? 0u : SWP_NOMOVE) | (size ? 0u : SWP_NOSIZE) | SWP_NOZORDER;
            g_thread->user_rsp = wp;
            win_call_proc(w, WM_WINDOWPOSCHANGED, 0, (u32)wp, 1);
            g_thread->user_rsp = old_rsp;
        }
    } else if (uok(wp, sizeof(WinWindowPos), 1)) {
        WinWindowPos *d = (WinWindowPos *)wp;
        d->hwnd = hwnd_of(w);
        d->hwnd_insert_after = 0;
        d->x = m->r.x0;
        d->y = m->r.y0;
        d->cx = m->r.x1 - m->r.x0;
        d->cy = m->r.y1 - m->r.y0;
        d->flags = (move ? 0u : SWP_NOMOVE) | (size ? 0u : SWP_NOSIZE) | SWP_NOZORDER;
        g_thread->user_rsp = wp;
        win_call_proc(w, WM_WINDOWPOSCHANGED, 0, wp, 1);
        g_thread->user_rsp = old_rsp;
    }
}

int gp_has_pos_dirty(GuiProc *gp, u32 tid)
{
    if (!gp || !gp->any_pos_dirty) {
        return 0;
    }

    for (int i = 0; i < MAX_GUI_WIN; i++) {
        const Win *w = &g_wins[i];
        if (w->used && !w->is_child && w->wm && w->owner == g_proc && w->tid == tid &&
            w->pos_dirty) {
            return 1;
        }
    }
    return 0;
}

int gp_flush_pos(GuiProc *gp)
{
    if (!gp || !gp->any_pos_dirty) {
        return 0;
    }

    u32 tid = g_thread->tid;
    int dispatched = 0, any_other = 0;
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        Win *w = &g_wins[i];
        if (!w->used || w->is_child || !w->wm || w->owner != g_proc || !w->pos_dirty) {
            continue;
        }

        if (w->tid != tid) {
            any_other = 1;
            continue;
        }

        u8 d = w->pos_dirty;
        w->pos_dirty = 0;
        win_send_pos_changed(w, (d & 1u) != 0, (d & 2u) != 0);
        dispatched = 1;
    }

    if (!any_other) {
        int left = 0;
        for (int i = 0; i < MAX_GUI_WIN; i++) {
            if (g_wins[i].used && g_wins[i].owner == g_proc && g_wins[i].pos_dirty) {
                left = 1;
                break;
            }
        }

        if (!left) {
            gp->any_pos_dirty = 0;
        }
    }

    return dispatched;
}

void win_flush_pos_now(Win *w)
{
    if (!w || !w->used || !w->pos_dirty || w->owner != g_proc || w->tid != g_thread->tid) {
        return;
    }

    u8 d = w->pos_dirty;
    w->pos_dirty = 0;
    win_send_pos_changed(w, (d & 1u) != 0, (d & 2u) != 0);
}

/* Probe WM_NCCALCSIZE(TRUE, &NCCALCSIZE_PARAMS) to detect apps that remove
   the OS title bar (Chromium/Brave, Pale Moon, Electron) and switch them to
   WF_CUSTOM_FRAME. Returns 1 if the frame mode (and thus client rect) changed. */
int win_probe_nccalcsize(Win *w)
{
    if (!w || !w->used || w->is_child || w->msg_only || !w->wm || IS_BUILTIN_PROC(w->wndproc)) {
        return 0;
    }

    if (!decorated(w->style)) {
        return 0;
    }

    if (w->owner != g_proc || w->tid != g_thread->tid) {
        return 0;
    }

    u32 serial = w->serial;
    Rect orig = w->wm->r;
    u64 old_rsp = g_thread->user_rsp, sp = (old_rsp - 128 - 96) & ~15ull;

    if (!uok(sp, 96, 1)) {
        return 0;
    }

    u64 wp = sp + sizeof(WinNcCalcSizeParams);
    memcpy((void *)(sp + 0), &orig, 16);
    memcpy((void *)(sp + 16), &orig, 16);
    memcpy((void *)(sp + 32), &orig, 16);

    if (IS_WOW64) {
        *(u32 *)(sp + 48) = (u32)wp;
        *(u32 *)(wp + 0) = (u32)hwnd_of(w);
        *(u32 *)(wp + 4) = 0;
        *(i32 *)(wp + 8) = orig.x0;
        *(i32 *)(wp + 12) = orig.y0;
        *(i32 *)(wp + 16) = orig.x1 - orig.x0;
        *(i32 *)(wp + 20) = orig.y1 - orig.y0;
        *(u32 *)(wp + 24) = SWP_FRAMECHANGED | SWP_NOZORDER;
        g_thread->user_rsp = sp;
        win_call_proc(w, WM_NCCALCSIZE, 1, (u32)sp, 1);
    } else {
        *(u64 *)(sp + 48) = wp;
        *(u64 *)(wp + 0) = hwnd_of(w);
        *(u64 *)(wp + 8) = 0;
        *(i32 *)(wp + 16) = orig.x0;
        *(i32 *)(wp + 20) = orig.y0;
        *(i32 *)(wp + 24) = orig.x1 - orig.x0;
        *(i32 *)(wp + 28) = orig.y1 - orig.y0;
        *(u32 *)(wp + 32) = SWP_FRAMECHANGED | SWP_NOZORDER;
        g_thread->user_rsp = sp;
        win_call_proc(w, WM_NCCALCSIZE, 1, sp, 1);
    }

    g_thread->user_rsp = old_rsp;

    if (!w->used || w->serial != serial || !w->wm) {
        return 0;
    }

    Rect calc = orig;

    if (uok(sp, 16, 0)) {
        memcpy(&calc, (const void *)sp, 16);
    }

    i32 top_inset = calc.y0 - orig.y0;
    int custom = (top_inset < NC_TOP / 2);
    u32 before = w->wm->flags;
    wm_set_custom_frame(w->wm, custom);

    if (w->wm->flags != before) {
        Rect cr = win_client(w);
        w->invalid = cr;
        w->erase = 1;
        invalidate_children(w, cr, 1, 0);
        return 1;
    }

    return 0;
}

/* CreateWindowEx(exstyle, class, title, style, x, y, w, h, parent, menu, instance, param) */
u64 create_window(u64 *a, int wide)
{
    GuiProc *gp = gp_get();
    u32 exstyle = (u32)a[0], style = (u32)a[3];
    i32 x = (i32)a[4], y = (i32)a[5], cw = (i32)a[6], ch = (i32)a[7];
    int is_child = (style & WS_CHILD) != 0;
    int decor = !is_child && decorated(style);
    char title[128] = "";
    char requested_class[256] = "";
    Class *c;
    Win *w = NULL, *par = NULL;

    if (!gp) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (is_child) {
        par = win_mine(a[8]);
        if (!par) {
            return fail(ERROR_INVALID_WINDOW_HANDLE);
        }
    }

    if (!(c = class_find(gp, a[1], wide))) {
        return fail(ERROR_CANNOT_FIND_WND_CLASS);
    }

    if (!IS_INTRESOURCE(a[1])) {
        w32_ucopy(a[1], wide, requested_class, sizeof requested_class);
    }

    if (a[2] && w32_ucopy(a[2], wide, title, sizeof title) == -1) {
        return fail(ERROR_NOACCESS);
    }

    for (int i = 0; i < MAX_GUI_WIN && !w; i++) {
        if (!g_wins[i].used) {
            w = &g_wins[i];
        }
    }

    if (!w) {
        limit_full(g_proc, LIM_WINDOWS, MAX_GUI_WIN);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    limit_used(g_proc, LIM_WINDOWS, (u32)(w - g_wins) + 1, MAX_GUI_WIN);

    int msg_only = !is_child && (a[8] == (u64)(i64)HWND_MESSAGE);
    u64 owner_parent = 0;

    if (!is_child && a[8] && a[8] != (u64)(i64)HWND_MESSAGE && a[8] != HWND_DESKTOP_WIN) {
        Win *ow = win_get(a[8]);
        if (ow && ow->owner == g_proc) {
            owner_parent = a[8];
        }
    }

    if (is_child) {
        x = (x == CW_USEDEFAULT) ? 0 : crd(x);
        y = (y == CW_USEDEFAULT) ? 0 : crd(y);
        cw = (cw == CW_USEDEFAULT || cw < 0) ? 0 : crd(cw);
        ch = (ch == CW_USEDEFAULT || ch < 0) ? 0 : crd(ch);
    } else if (msg_only) {
        decor = 0;
        style &= ~WS_VISIBLE;
        x = y = 0;
        cw = ch = 1;
    } else {
        if (x == CW_USEDEFAULT || y == CW_USEDEFAULT) {
            x = y = -1; /* the window manager places it */
        } else {
            x = crd(x);

            y = crd(y);
            if (decor && y < 0) {
                y = 0; /* keep title bar on screen */
            }
        }

        if (cw == CW_USEDEFAULT || ch == CW_USEDEFAULT) {
            cw = 640, ch = 480;
        }

        cw = crd(cw) - (decor ? NC_LEFT + NC_RIGHT : 0); /* outer size -> client size */
        ch = crd(ch) - (decor ? NC_TOP + NC_BOTTOM : 0);
    }

    win_resolve_combo(requested_class[0] ? requested_class : c->name, style, &c, &ch);

    memset(w, 0, sizeof *w);
    w->used = 1;
    w->msg_only = msg_only;
    w->is_child = is_child;

    if (is_child) {
        gp->child_cnt++;
    }

    w->visible = is_child ? ((style & WS_VISIBLE) != 0) : 0;
    w->disabled = (style & WS_DISABLED) != 0;
    w->builtin_ctrl = c->builtin_ctrl;
    w->serial = ++g_serial;
    w->tid = g_thread->tid;
    w->owner = g_proc;
    w->parent = is_child ? a[8] : owner_parent;
    w->ctrl_id = a[9];
    w->menu_bar_hover = -1;
    w->hinst = a[10] ? a[10] : g_mods[0].base;

    if (!is_child && !msg_only) {
        if (!menu_attach_initial(w, a[9], c->hinst ? c->hinst : w->hinst, c->menu_id,
                                 c->menu_name)) {
            win_free(w);
            return 0;
        }

        w->menu_bar_dirty = (w->menu != 0u);
    }

    w->wndproc = c->wndproc;
    w->style = style;
    w->exstyle = exstyle;
    w->cls_style = c->style;
    w->has_bg = c->has_bg;
    w->bg = c->has_bg ? c->bg : g_syscolor[COLOR_WINDOW];
    w->background_brush = c->hbr;
    w->sb[SB_HORZ].max = 100;
    w->sb[SB_VERT].max = 100;
    w->sb[SB_HORZ].visible = (style & WS_HSCROLL) != 0;
    w->sb[SB_VERT].visible = (style & WS_VSCROLL) != 0;
    kstrlcpy(w->class_name, requested_class[0] ? requested_class : c->name, sizeof w->class_name);
    kstrlcpy(w->text, title, sizeof w->text);
    ctrl_init_state(w, title);

    if (is_child) {
        w->child_rc = rect_wh(x, y, cw, ch);
    } else {
        u32 wflags = win_wm_flags(w);

        w->wm =
            wm_create(title, x, y, cw < 1 ? 1 : cw, ch < 1 ? 1 : ch, wflags, win_event, w, g_proc);
        if (!w->wm) {
            win_free(w);
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        Surface s = wm_client(w->wm);
        w->wm->bg = w->bg;

        if (!msg_only && w->parent) {
            Win *ow = win_live(w->parent);
            if (ow && !ow->is_child && ow->wm && ow->wm != w->wm) {
                w->wm->owner_win = ow->wm;
            }
        }

        if (exstyle & WS_EX_LAYERED) {
            /* Layered windows stay transparent until SetLayeredWindowAttributes or
             * UpdateLayeredWindow. */
            w->wm->alpha = 0;
            gfx_fill(&s, NULL, rect(0, 0, s.w, s.h), 0u);
        } else {
            gfx_fill(&s, NULL, rect(0, 0, s.w, s.h), w->bg);
        }
    }

    u64 h = hwnd_of(w), proc = w->wndproc;
    u32 serial = w->serial;
    int alive = 1, ok = 1;

    if (!IS_BUILTIN_PROC(proc)) {
        /* WM_NCCREATE and WM_CREATE get a CREATESTRUCT on the user stack. */
        u64 old_rsp = g_thread->user_rsp, cs = (old_rsp - 128 - sizeof(WinCreateStruct)) & ~15ull;
        ok = 0;

        if (IS_WOW64) {
            if (uok(cs, sizeof(WinCreateStruct32), 1)) {
                WinCreateStruct32 *d = (WinCreateStruct32 *)cs;
                d->create_params = (u32)a[11];
                d->instance = (u32)a[10];
                d->menu = (u32)a[9];
                d->parent = (u32)a[8];

                if (is_child) {
                    d->cy = ch;
                    d->cx = cw;
                    d->y = y;
                    d->x = x;
                } else {
                    d->cy = w->wm->r.y1 - w->wm->r.y0;
                    d->cx = w->wm->r.x1 - w->wm->r.x0;
                    d->y = w->wm->r.y0;
                    d->x = w->wm->r.x0;
                }

                d->style = (i32)style;
                d->name = (u32)a[2];
                d->class_name = (u32)a[1];
                d->ex_style = exstyle;
                g_thread->user_rsp = cs;
                ok = (u32)call_user(proc, h, WM_NCCREATE, 0, (u32)cs) != 0;

                alive = w->used && w->serial == serial;
                if (ok && alive) {
                    ok = (i32)(u32)call_user(proc, h, WM_CREATE, 0, (u32)cs) != -1;

                    alive = w->used && w->serial == serial;
                    if (!ok && alive) {
                        win_destroy(w);
                    }

                    alive = alive && ok;
                }

                g_thread->user_rsp = old_rsp;
            }
        } else if (uok(cs, sizeof(WinCreateStruct), 1)) {
            u64 *q = (u64 *)cs;
            i32 *d = (i32 *)cs;
            q[0] = a[11]; /* lpCreateParams, hInstance, hMenu, hwndParent */
            q[1] = a[10];
            q[2] = a[9];
            q[3] = a[8];

            if (is_child) {
                d[8] = ch;
                d[9] = cw;
                d[10] = y;
                d[11] = x;
            } else {
                d[8] = w->wm->r.y1 - w->wm->r.y0;
                d[9] = w->wm->r.x1 - w->wm->r.x0;
                d[10] = w->wm->r.y0;
                d[11] = w->wm->r.x0;
            }

            q[6] = style;
            q[7] = a[2]; /* lpszName, lpszClass, dwExStyle */
            q[8] = a[1];
            q[9] = exstyle;
            g_thread->user_rsp = cs;
            ok = call_user(proc, h, WM_NCCREATE, 0, cs) != 0;

            alive = w->used && w->serial == serial;
            if (ok && alive) {
                ok = (i64)call_user(proc, h, WM_CREATE, 0, cs) != -1;

                alive = w->used && w->serial == serial;
                if (!ok && alive) {
                    win_destroy(w);
                }

                alive = alive && ok;
            }

            g_thread->user_rsp = old_rsp;
        }
    }

    if (!ok || !alive) {
        if (alive) {
            win_free(w); /* refused by WM_NCCREATE (or no stack) */
        }

        return fail(ERROR_INVALID_PARAMETER);
    }

    if (is_child) {
        Rect cr = win_client(w);

        if (w->visible) {
            invalidate(w, cr, 1);
        }
    } else if (!msg_only) {
        win_probe_nccalcsize(w);

        if (!w->used || w->serial != serial) {
            return h;
        }

        if ((style & WS_MAXIMIZE) && w->wm && !w->wm->maximized) {
            wm_toggle_max(w->wm);
        }

        w->pos_dirty = 0;
        Rect cr = win_client(w);
        u64 sz_type = (w->wm && w->wm->maximized) ? SIZE_MAXIMIZED : SIZE_RESTORED;
        win_call_proc(w, WM_SIZE, sz_type, make_lp(cr.x1, cr.y1), wide);

        if (!w->used || w->serial != serial) {
            return h;
        }

        invalidate(w, cr, 1);

        if ((style & WS_VISIBLE) && w->wm) {
            win_paint_menu_bar(w);
            wm_show(w->wm, 1);

            if (!(w->wm->flags & WF_NOFOCUS)) {
                wm_focus(w->wm);
            }
        }
    }

    return h;
}

u64 CreateWindowExA(u64 *a) { return create_window(a, 0); }

u64 CreateWindowExW(u64 *a) { return create_window(a, 1); }

u64 DestroyWindow(u64 *a)
{
    Win *w = win_mine(a[0]);
    if (!w) {
        return 0;
    }

    win_destroy(w);
    return 1;
}

/* ------------------------------------------------------- window state */

u64 ShowWindow(u64 *a)
{
    Win *w = win_live(a[0]);
    u32 cmd = (u32)a[1];

    if (!w) {
        return 0;
    }

    if (w->is_child) {
        int was = w->visible;
        int show = cmd != 0;
        w->visible = show;

        if (show) {
            w->style |= WS_VISIBLE;
        } else {
            w->style &= ~WS_VISIBLE;
        }

        Win *par = win_get(w->parent);

        if (show) {
            invalidate(w, win_client(w), 1);
        } else if (par && par->used) {
            invalidate(par, w->child_rc, 1);
        }

        return (u64)was;
    }

    int was = w->wm->visible;

    if (cmd == SW_HIDE) {
        wm_show(w->wm, 0);
    } else if (cmd == SW_SHOWMINIMIZED || cmd == SW_MINIMIZE || cmd == SW_SHOWMINNOACTIVE) {
        wm_show(w->wm, 1);
        wm_minimize(w->wm);
    } else {
        wm_show(w->wm, 1);

        if (cmd == SW_MAXIMIZE && !w->wm->maximized) {
            wm_toggle_max(w->wm);
        } else if ((cmd == SW_SHOWNORMAL || cmd == SW_RESTORE) && w->wm->maximized) {
            wm_toggle_max(w->wm);
        }

        if (cmd != SW_SHOWNOACTIVATE && cmd != SW_SHOWNA && !(w->wm->flags & WF_NOFOCUS)) {
            wm_focus(w->wm);
        }

        win_mark_dirty(w);

        if (w->pos_dirty && w->owner == g_proc && w->tid == g_thread->tid) {
            u8 d = w->pos_dirty;
            w->pos_dirty = 0;
            win_send_pos_changed(w, (d & 1u) != 0, (d & 2u) != 0);
        }
    }

    return (u64)was;
}

/* Move and/or give the window a new OUTER size. */
static void win_place(Win *w, i32 x, i32 y, i32 ow, i32 oh, int move, int size)
{
    if (w->is_child) {
        Rect old_rc = w->child_rc;
        i32 nx = move ? x : old_rc.x0;
        i32 ny = move ? y : old_rc.y0;
        i32 nw = size ? (ow < 0 ? 0 : ow) : (old_rc.x1 - old_rc.x0);
        i32 nh = size ? (oh < 0 ? 0 : oh) : (old_rc.y1 - old_rc.y0);
        w->child_rc = rect_wh(nx, ny, nw, nh);

        Win *par = win_get(w->parent);
        if (par && par->used) {
            invalidate(par, old_rc, 1);

            if (w->visible) {
                invalidate(par, w->child_rc, 1);
            }
        }

        if (w->visible) {
            invalidate(w, win_client(w), 1);
        }

        if (size) {
            if (w->owner == g_proc && w->tid == g_thread->tid) {
                win_call_proc(w, WM_SIZE, 0, make_lp(nw, nh), 1);
            } else {
                post(w->owner->gui_state, hwnd_of(w), WM_SIZE, 0, make_lp(nw, nh));
            }
        }

        return;
    }

    Window *m = w->wm;
    if (m->maximized &&
        ((size && (ow != g_scr_w || oh != g_scr_h - PANEL_H)) || (move && (x != 0 || y != 0)))) {
        m->maximized = 0;
    }

    Rect c = wm_client_rect(m);
    i32 cw = ow - ((m->r.x1 - m->r.x0) - (c.x1 - c.x0)),
        ch = oh - ((m->r.y1 - m->r.y0) - (c.y1 - c.y0));

    if (move) {
        if ((m->flags & (WF_DECOR | WF_CUSTOM_FRAME)) && y < 0) {
            y = 0;
        }

        wm_move(m, x, y);
    }

    cw = cw < 1 ? 1 : cw > MAX_BITMAP ? MAX_BITMAP : cw;

    ch = ch < 1 ? 1 : ch > MAX_BITMAP ? MAX_BITMAP : ch;
    if (size && (cw != c.x1 - c.x0 || ch != c.y1 - c.y0)) {
        wm_resize(m, cw, ch); /* -> WE_RESIZE */
    }

    w->pos_dirty = 0;
    win_send_pos_changed(w, move, size);
}

/* MoveWindow(hwnd, x, y, w, h, repaint) */
u64 MoveWindow(u64 *a)
{
    Win *w = win_live(a[0]);
    if (!w) {
        return 0;
    }

    win_place(w, A32(1), A32(2), A32(3), A32(4), 1, 1);
    return 1;
}

/* SetWindowPos(hwnd, after, x, y, w, h, flags) */
u64 SetWindowPos(u64 *a)
{
    Win *w = win_live(a[0]);
    u32 f = (u32)a[6];

    if (!w) {
        return 0;
    }

    int frame_changed = 0;

    if ((f & SWP_FRAMECHANGED) && !w->is_child) {
        frame_changed = win_probe_nccalcsize(w);
    }

    if (!w->used) {
        return 0;
    }

    win_place(w, A32(2), A32(3), A32(4), A32(5), !(f & SWP_NOMOVE), !(f & SWP_NOSIZE));

    if (frame_changed && (f & SWP_NOSIZE)) {
        w->pos_dirty = 0;
        win_send_pos_changed(w, 0, 1);
    }

    if (!(f & SWP_NOZORDER) && !w->is_child &&
        (a[1] == HWND_TOP || a[1] == (u64)(i64)HWND_TOPMOST) && w->wm) {
        wm_raise(w->wm);
    }

    if (f & SWP_HIDEWINDOW) {
        if (w->is_child) {
            u64 b[2] = {a[0], SW_HIDE};
            ShowWindow(b);
        } else if (w->wm) {
            wm_show(w->wm, 0);
        }
    }

    if (f & SWP_SHOWWINDOW) {
        if (w->is_child) {
            u64 b[2] = {a[0], SW_SHOW};
            ShowWindow(b);
        } else if (w->wm) {
            wm_show(w->wm, 1);
            win_mark_dirty(w);
        }
    }

    return 1;
}

u64 GetClientRect(u64 *a)
{
    if (a[0] == HWND_DESKTOP_WIN) {
        return put_rect(a[1], rect(0, 0, g_scr_w, g_scr_h)) ? 1 : fail(ERROR_NOACCESS);
    }

    Win *w = win_live_query(a[0]);
    if (!w) {
        return 0;
    }

    return put_rect(a[1], win_client(w)) ? 1 : fail(ERROR_NOACCESS);
}

u64 GetWindowRect(u64 *a)
{
    if (a[0] == HWND_DESKTOP_WIN) {
        return put_rect(a[1], rect(0, 0, g_scr_w, g_scr_h)) ? 1 : fail(ERROR_NOACCESS);
    }

    Win *w = win_live_query(a[0]);
    if (!w) {
        return 0;
    }

    if (w->is_child) {
        i32 ox = 0, oy = 0;
        win_screen_origin(w, &ox, &oy);
        Rect r = rect_wh(ox, oy, w->child_rc.x1 - w->child_rc.x0, w->child_rc.y1 - w->child_rc.y0);
        return put_rect(a[1], r) ? 1 : fail(ERROR_NOACCESS);
    }

    return put_rect(a[1], w->wm->r) ? 1 : fail(ERROR_NOACCESS);
}

static u64 map_point(u64 *a, i32 sign) /* POINT between client and screen coordinates */
{
    Win *w = win_live_query(a[0]);
    i32 *pt = (i32 *)a[1];

    if (!w) {
        return 0;
    }

    if (!uok(a[1], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    i32 ox = 0, oy = 0;
    win_screen_origin(w, &ox, &oy);
    pt[0] = crd(pt[0]) + sign * ox;
    pt[1] = crd(pt[1]) + sign * oy;
    return 1;
}

u64 ClientToScreen(u64 *a) { return map_point(a, 1); }

u64 ScreenToClient(u64 *a) { return map_point(a, -1); }

u64 win_set_text_buf(Win *w, u64 src, int wide)
{
    if (w->builtin_ctrl == CTRL_EDIT && w->ctrl_pages) {
        EditState *es = (EditState *)w->ctrl_pages;
        es->len = 0;
        es->buf[0] = 0;

        if (src) {
            i64 k = w32_ucopy(src, wide, es->buf, EDIT_CAP + 1);
            if (k == -1) {
                return fail(ERROR_NOACCESS);
            }

            es->len = k < 0 ? EDIT_CAP : (u32)k;
        }

        es->caret = es->sel_start = es->sel_end = 0;
        es->scroll_y = es->scroll_x = 0;
        es->modified = 0;
        invalidate(w, win_client(w), 1);
        return 1;
    }

    char title[128] = "";

    if (src && w32_ucopy(src, wide, title, sizeof title) == -1) {
        return fail(ERROR_NOACCESS);
    }

    kstrlcpy(w->text, title, sizeof w->text);

    if (w->wm) {
        wm_set_title(w->wm, title);
    } else {
        invalidate(w, win_client(w), 1);
    }

    return 1;
}

u64 win_get_text_buf(Win *w, u64 dst, i32 cap, int wide)
{
    if (cap <= 0) {
        return 0;
    }

    const char *src = w->wm ? w->wm->title : w->text;
    u64 n = 0;

    if (w->builtin_ctrl == CTRL_EDIT && w->ctrl_pages) {
        src = ((const EditState *)w->ctrl_pages)->buf;
        n = (u64)((const EditState *)w->ctrl_pages)->len;
    } else if (w->builtin_ctrl == CTRL_LISTBOX && w->ctrl_pages && win_is_combo_class(w)) {
        const ListState *ls = (const ListState *)w->ctrl_pages;
        if (ls->cursel >= 0 && (u32)ls->cursel < ls->count) {
            src = ls->items[ls->cursel];
        }

        n = kstrlen(src);
    } else {
        n = kstrlen(src);
    }

    if (n > (u64)cap - 1) {
        n = (u64)cap - 1;
    }

    if (!uok(dst, (n + 1) << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (wide) {
        u16 *out = (u16 *)dst;
        for (u64 i = 0; i < n; i++) {
            out[i] = (u8)src[i];
        }
        out[n] = 0;
    } else {
        memcpy((void *)dst, src, (usize)n);
        ((char *)dst)[n] = 0;
    }

    return n;
}

u64 SetWindowTextA(u64 *a) { return set_window_text(a, 0); }

u64 SetWindowTextW(u64 *a) { return set_window_text(a, 1); }

u64 GetWindowTextA(u64 *a)
{
    Win *w = win_live(a[0]);
    return w ? win_get_text_buf(w, a[1], (i32)a[2], 0) : 0;
}

u64 GetWindowTextLengthA(u64 *a)
{
    Win *w = win_live(a[0]);
    return w ? win_get_text_len(w) : 0;
}

u64 GetWindowTextLengthW(u64 *a)
{
    Win *w = win_live(a[0]);
    return w ? win_get_text_len(w) : 0;
}

/* Get/SetWindowLongPtr(hwnd, index[, value]) */
static u64 window_long(u64 *a, int set)
{
    Win *w = win_mine(a[0]);
    u64 old, v = a[2];
    i32 idx = (i32)a[1];

    if (!w) {
        return 0;
    }

    if (idx >= 0) {
        int wow64 = (g_proc != NULL && g_proc->is_wow64);

        if (w->is_dlg) {
            i32 dlgproc_idx = wow64 ? DWL_DLGPROC : DWLP_DLGPROC;
            i32 dlguser_idx = wow64 ? DWL_USER : (i32)DWLP_USER;

            if (idx == DWLP_MSGRESULT) {
                old = w->dlg_msgresult;

                if (set) {
                    w->dlg_msgresult = v;
                }

                return old;
            }

            if (idx == dlgproc_idx) {
                old = w->dlg_proc;

                if (set) {
                    if (wow64 && v && !IS_BUILTIN_PROC(v) && v < WOW64_BASE) {
                        v = (v >= (WOW64_USER_MIN - WOW64_BASE) &&
                             v < (WOW64_USER_MAX - WOW64_BASE))
                                ? (WOW64_BASE + v)
                                : ~0ull;
                    }

                    w->dlg_proc = v;
                }

                return old;
            }

            if (idx == dlguser_idx) {
                old = w->dlg_user;

                if (set) {
                    w->dlg_user = v;
                }

                return old;
            }
        }

        if (wow64 && (idx & 3) == 0 && idx < (i32)(ARRAY_LEN(w->wnd_extra) * 4u)) {
            old = w->wnd_extra[idx / 4];

            if (set) {
                w->wnd_extra[idx / 4] = v;
            }

            return old;
        }

        if (!wow64 && (idx & 7) == 0 && idx < (i32)(ARRAY_LEN(w->wnd_extra) * 8u)) {
            old = w->wnd_extra[idx / 8];

            if (set) {
                w->wnd_extra[idx / 8] = v;
            }

            return old;
        }

        return fail(ERROR_INVALID_INDEX);
    }

    switch (idx) {
    case GWLP_USERDATA:
        old = w->userdata;

        if (set) {
            w->userdata = v;
        }

        break;
    case GWLP_WNDPROC:
        old = w->wndproc;

        if (set) {
            w->wndproc = v;
        }

        break;
    case GWLP_HINSTANCE: old = w->hinst ? w->hinst : g_mods[0].base; break;
    case GWLP_HWNDPARENT:
        old = w->parent;

        if (set) {
            if (v == HWND_DESKTOP_WIN) {
                v = 0;
            }

            if (v != 0) {
                Win *np = win_mine(v);
                if (!np || np == w || win_is_descendant(np, w)) {
                    return fail(np ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE);
                }
            }

            w->parent = v;

            if (!w->is_child && w->wm) {
                Win *ow = v ? win_live(v) : NULL;
                w->wm->owner_win =
                    (ow && !ow->is_child && ow->wm && ow->wm != w->wm) ? ow->wm : NULL;
            }
        }

        break;
    case GWLP_ID:
        old = w->ctrl_id;

        if (set) {
            w->ctrl_id = v;
        }

        break;
    case GWL_STYLE:
        if (!w->is_child && w->wm) {
            u32 cur = w->style & ~(WS_VISIBLE | WS_MINIMIZE | WS_MAXIMIZE);

            if (w->wm->visible) {
                cur |= WS_VISIBLE;
            }

            if (w->wm->minimized) {
                cur |= WS_MINIMIZE;
            }

            if (w->wm->maximized) {
                cur |= WS_MAXIMIZE;
            }

            w->style = cur;
        }

        old = w->style;

        if (set) {
            u32 prev_style = w->style;
            w->style = (u32)v;
            w->disabled = (w->style & WS_DISABLED) != 0;

            if ((prev_style ^ w->style) & WS_VSCROLL) {
                w->sb[SB_VERT].visible = (w->style & WS_VSCROLL) != 0;
            }

            if ((prev_style ^ w->style) & WS_HSCROLL) {
                w->sb[SB_HORZ].visible = (w->style & WS_HSCROLL) != 0;
            }
        }

        break;
    case GWL_EXSTYLE:
        old = w->exstyle;

        if (set) {
            u32 prev_ex = w->exstyle;
            w->exstyle = (u32)v;

            if (!w->is_child && w->wm) {
                u32 prev = w->wm->flags;
                u32 nf = win_wm_flags(w) | ((w->exstyle & WS_EX_LAYERED) ? (prev & WF_ALPHA) : 0u);
                /* Keep existing WF_DECOR/WF_RESIZE/WF_CUSTOM_FRAME untouched unless recalculated.
                 */
                u32 keep = WF_DECOR | WF_RESIZE | WF_CUSTOM_FRAME;
                w->wm->flags = (prev & keep) | (nf & ~keep);

                if ((prev_ex & WS_EX_LAYERED) && !(w->exstyle & WS_EX_LAYERED)) {
                    w->wm->alpha = 255;
                    w->wm->has_colorkey = 0;
                    wm_damage_all(w->wm);
                } else if (!(prev_ex & WS_EX_LAYERED) && (w->exstyle & WS_EX_LAYERED)) {
                    w->wm->alpha = 0;
                    w->wm->has_colorkey = 0;
                    wm_damage_all(w->wm);
                }

                if ((prev ^ w->wm->flags) & (WF_NOLIST | WF_NOFOCUS)) {
                    desktop_windows_changed();
                }

                if ((prev ^ w->wm->flags) & WF_ALPHA) {
                    wm_damage_all(w->wm);
                }
            }
        }

        break;
    default: return fail(ERROR_INVALID_INDEX);
    }
    return old;
}

u64 GetWindowLongPtrA(u64 *a) { return window_long(a, 0); }

u64 GetWindowLongPtrW(u64 *a) { return window_long(a, 0); }

u64 SetWindowLongPtrA(u64 *a) { return window_long(a, 1); }

u64 SetWindowLongPtrW(u64 *a) { return window_long(a, 1); }

u64 GetWindowLongA(u64 *a) { return (u32)window_long(a, 0); }

u64 GetWindowLongW(u64 *a) { return (u32)window_long(a, 0); }

u64 SetWindowLongA(u64 *a) { return (u32)window_long(a, 1); }

u64 SetWindowLongW(u64 *a) { return (u32)window_long(a, 1); }

static u64 call_wnd_proc(u64 *a, int wide)
{
    if (!a[0]) {
        return 0;
    }

    if (IS_BUILTIN_PROC(a[0])) {
        Win *w = win_mine(a[1]);
        return w ? ctrl_proc(w, (int)(a[0] - BUILTIN_PROC_BASE), (u32)a[2], a[3], a[4], wide) : 0;
    }

    return call_user(a[0], a[1], a[2], a[3], a[4]);
}

u64 CallWindowProcA(u64 *a) { return call_wnd_proc(a, 0); }

u64 CallWindowProcW(u64 *a) { return call_wnd_proc(a, 1); }

u64 InvalidateRgn(u64 *a)
{
    u64 b[3] = {a[0], 0, a[2]};
    return InvalidateRect(b);
}

u64 RedrawWindow(u64 *a)
{
    u64 b[3] = {a[0], a[1], 1};
    return InvalidateRect(b);
}

/* WINDOWPLACEMENT: 44 bytes (length, flags, showCmd, ptMin(8), ptMax(8), rcNormal(16)) */
u64 GetWindowPlacement(u64 *a)
{
    Win *w = win_live(a[0]);
    if (!w) {
        return 0;
    }

    if (!uok(a[1], sizeof(WinWindowPlacement), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u8 wp[sizeof(WinWindowPlacement)];
    memset(wp, 0, sizeof wp);
    *(u32 *)(wp + 0) = (u32)sizeof(WinWindowPlacement);
    *(u32 *)(wp + 8) = (w->wm && w->wm->minimized)   ? SW_SHOWMINIMIZED
                       : (w->wm && w->wm->maximized) ? SW_SHOWMAXIMIZED
                                                     : SW_SHOWNORMAL;
    Rect r = w->wm ? (w->wm->maximized ? w->wm->restore : w->wm->r) : w->child_rc;
    memcpy(wp + WIN_OFF(WinWindowPlacement, normal_pos), &r, sizeof(WinRect));
    memcpy((void *)a[1], wp, sizeof wp);
    return 1;
}

u64 SetWindowPlacement(u64 *a)
{
    Win *w = win_live(a[0]);
    if (!w) {
        return 0;
    }

    if (!uok(a[1], sizeof(WinWindowPlacement), 0)) {
        return fail(ERROR_NOACCESS);
    }

    u8 wp[sizeof(WinWindowPlacement)];
    memcpy(wp, (const void *)a[1], sizeof wp);
    u32 show = *(const u32 *)(wp + 8);
    Rect r;
    memcpy(&r, wp + WIN_OFF(WinWindowPlacement, normal_pos), sizeof(WinRect));

    if (!w->is_child && w->wm) {
        if (show == SW_SHOWMAXIMIZED) {
            if (r.x1 > r.x0 && r.y1 > r.y0) {
                w->wm->restore = r;
            }

            if (!w->wm->maximized) {
                wm_toggle_max(w->wm);
            }

            if (w->pos_dirty && w->owner == g_proc && w->tid == g_thread->tid) {
                u8 d = w->pos_dirty;
                w->pos_dirty = 0;
                win_send_pos_changed(w, (d & 1u) != 0, (d & 2u) != 0);
            }

            return 1;
        }

        if (w->wm->maximized) {
            w->wm->maximized = 0;
            wm_damage_all(w->wm);
        }

        if (r.x1 > r.x0 && r.y1 > r.y0) {
            win_place(w, crd(r.x0), crd(r.y0), crd(r.x1 - r.x0), crd(r.y1 - r.y0), 1, 1);
        }

        if (show == SW_SHOWMINIMIZED || show == SW_MINIMIZE || show == SW_SHOWMINNOACTIVE) {
            wm_minimize(w->wm);
        }

        return 1;
    }

    if (r.x1 > r.x0 && r.y1 > r.y0) {
        win_place(w, crd(r.x0), crd(r.y0), crd(r.x1 - r.x0), crd(r.y1 - r.y0), 1, 1);
    }

    return 1;
}

static int prop_key(u64 p, int wide, char *out, usize cap)
{
    if (p < 0x10000ull) {
        ksnprintf(out, cap, "#%llu", p);
        return 1;
    }

    return w32_ucopy(p, wide, out, cap) >= 0;
}

static u64 set_prop(u64 *a, int wide)
{
    Win *w = win_mine(a[0]);
    char key[48];

    if (!w || !prop_key(a[1], wide, key, sizeof key)) {
        return 0;
    }

    int free_i = -1;
    for (int i = 0; i < MAX_PROPS; i++) {
        if (w->props[i].used && !kstricmp(w->props[i].key, key)) {
            w->props[i].val = a[2];
            return 1;
        }

        if (!w->props[i].used && free_i < 0) {
            free_i = i;
        }
    }

    if (free_i < 0) {
        return 0;
    }

    w->props[free_i].used = 1;
    kstrlcpy(w->props[free_i].key, key, sizeof w->props[free_i].key);
    w->props[free_i].val = a[2];
    return 1;
}

static u64 get_prop(u64 *a, int wide)
{
    Win *w = win_get(a[0]);
    char key[48];

    if (!w || !prop_key(a[1], wide, key, sizeof key)) {
        return 0;
    }

    for (int i = 0; i < MAX_PROPS; i++) {
        if (w->props[i].used && !kstricmp(w->props[i].key, key)) {
            return w->props[i].val;
        }
    }
    return 0;
}

static u64 remove_prop(u64 *a, int wide)
{
    Win *w = win_mine(a[0]);
    char key[48];

    if (!w || !prop_key(a[1], wide, key, sizeof key)) {
        return 0;
    }

    for (int i = 0; i < MAX_PROPS; i++) {
        if (w->props[i].used && !kstricmp(w->props[i].key, key)) {
            u64 old = w->props[i].val;
            w->props[i].used = 0;
            return old;
        }
    }
    return 0;
}

u64 SetPropA(u64 *a) { return set_prop(a, 0); }
u64 SetPropW(u64 *a) { return set_prop(a, 1); }
u64 GetPropA(u64 *a) { return get_prop(a, 0); }
u64 GetPropW(u64 *a) { return get_prop(a, 1); }
u64 RemovePropA(u64 *a) { return remove_prop(a, 0); }
u64 RemovePropW(u64 *a) { return remove_prop(a, 1); }

u64 IsIconic(u64 *a)
{
    Win *w = win_get(a[0]);
    return w && w->wm && w->wm->minimized;
}

u64 IsWindowUnicode(u64 *a) { return win_get(a[0]) != NULL; }

u64 GetActiveWindow(u64 *a) { return GetForegroundWindow(a); }

u64 SetWindowDisplayAffinity(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 IsProcessDPIAware(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetDpiForWindow(u64 *a)
{
    (void)a;
    return USER_DEFAULT_SCREEN_DPI;
}

u64 GetSystemMetricsForDpi(u64 *a) { return GetSystemMetrics(a); }

u64 SetCursorPos(u64 *a)
{
    if (desktop_secure_prompt_active()) {
        return fail(ERROR_ACCESS_DENIED);
    }

    wm_set_cursor_pos(A32(0), A32(1));
    return 1;
}

u64 ShowCursor(u64 *a)
{
    GuiProc *gp = gp_get();
    if (!gp) {
        return 0;
    }

    if ((u32)a[0]) {
        gp->cur_cnt++;
    } else {
        gp->cur_cnt--;
    }

    wm_set_cursor_visible(gp->cur_cnt >= 0);
    return (u64)(i64)gp->cur_cnt;
}

u64 ClipCursor(u64 *a)
{
    if (desktop_secure_prompt_active()) {
        return fail(ERROR_ACCESS_DENIED);
    }

    GuiProc *gp = gp_get();

    if (!a[0]) {
        if (gp) {
            gp->has_clip = 0;
        }

        wm_set_clip(NULL);
        return 1;
    }

    Rect r;

    if (!get_rect(a[0], &r)) {
        return fail(ERROR_NOACCESS);
    }

    if (gp) {
        gp->has_clip = 1;
    }

    wm_set_clip(&r);
    return 1;
}

u64 GetClipCursor(u64 *a)
{
    Rect r;
    wm_get_clip(&r);
    return put_rect(a[0], r) ? 1 : fail(ERROR_NOACCESS);
}

static void mouse_track_query(MouseTrackState *track, WinTrackMouseEvent *request)
{
    Win *tracked = track->hwnd ? win_get(track->hwnd) : NULL;

    if (!tracked || !tracked->used || tracked->serial != track->hwnd_serial) {
        mouse_track_reset(track);
    }

    request->flags = track->flags;
    request->hwnd_track = track->hwnd;
    request->hover_time = (track->flags & TME_HOVER) ? track->hover_time_ms : 0u;
}

static void mouse_track_cancel(MouseTrackState *track, u64 hwnd_track, u32 cancel_bits)
{
    if (track->hwnd != hwnd_track) {
        return;
    }

    track->flags &= ~cancel_bits;

    if (!(track->flags & TME_HOVER)) {
        track->hover_due_us = 0;
    }

    if (track->flags == 0) {
        track->hwnd = 0;
    }
}

static void mouse_track_start(GuiProc *gui_process, Win *window, u64 hwnd_track, u32 tracked_bits,
                              u32 hover_ms)
{
    MouseTrackState *track = &gui_process->mouse_track;

    if (track->hwnd == hwnd_track && track->hwnd_serial == window->serial) {
        track->flags |= tracked_bits;
    } else {
        track->hwnd = hwnd_track;
        track->hwnd_serial = window->serial;
        track->flags = tracked_bits;
        track->hover_due_us = 0;
    }

    if (tracked_bits & TME_HOVER) {
        track->hover_time_ms = hover_ms;
    }

    i32 cursor_x = 0;
    i32 cursor_y = 0;
    wm_cursor_pos(&cursor_x, &cursor_y);

    i32 origin_x = 0;
    i32 origin_y = 0;
    win_screen_origin(window, &origin_x, &origin_y);
    Rect client = win_client(window);
    i32 local_x = cursor_x - origin_x;
    i32 local_y = cursor_y - origin_y;
    Win *root_window = win_root(window);
    int cursor_inside = win_visible_tree(window) && rect_has(client, local_x, local_y) &&
                        root_window && wm_window_at(cursor_x, cursor_y) == root_window->wm;

    if (cursor_inside && track->last_hover_hwnd != 0 && track->last_hover_hwnd != hwnd_track) {
        cursor_inside = 0;
    }

    if (!cursor_inside) {
        if (track->flags & TME_LEAVE) {
            mouse_track_emit_leave(gui_process);
        }
    } else if (tracked_bits & TME_HOVER) {
        track->hover_x = local_x;
        track->hover_y = local_y;
        track->hover_due_us = time_us() + (u64)hover_ms * (u64)US_PER_MS;
    }
}

u64 TrackMouseEvent(u64 *a)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (!uok(a[0], sizeof(WinTrackMouseEvent), 1)) {
        return fail(ERROR_NOACCESS);
    }

    WinTrackMouseEvent request;
    memcpy(&request, (const void *)a[0], sizeof request);

    if (request.cb_size != sizeof(WinTrackMouseEvent)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (request.flags & TME_QUERY) {
        mouse_track_query(&gui_process->mouse_track, &request);
        memcpy((void *)a[0], &request, sizeof request);
        return 1u;
    }

    Win *window = win_mine(request.hwnd_track);

    if (!window) {
        return 0u;
    }

    if (request.flags & TME_NONCLIENT) {
        return fail(ERROR_CALL_NOT_IMPLEMENTED);
    }

    u32 tracked_bits = request.flags & (TME_HOVER | TME_LEAVE);

    if (request.flags & TME_CANCEL) {
        mouse_track_cancel(&gui_process->mouse_track, request.hwnd_track, tracked_bits);
        return 1u;
    }

    u32 hover_ms = (request.hover_time == 0u || request.hover_time == HOVER_DEFAULT)
                       ? (u32)HOVER_DEFAULT_MS
                       : request.hover_time;
    mouse_track_start(gui_process, window, request.hwnd_track, tracked_bits, hover_ms);
    return 1u;
}

u64 GetKeyboardLayout(u64 *a)
{
    (void)a;
    return 0x04090409ull;
}

u64 SendInput(u64 *a) { return (u32)a[0]; }

/* There is no touch input. */
u64 RegisterTouchWindow(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 CloseTouchInputHandle(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetTouchInputInfo(u64 *a)
{
    (void)a;
    return 0;
}

char vk_to_ascii_us(u32 vk, int shift)
{
    if (vk >= 'A' && vk <= 'Z') {
        return (char)(shift ? vk : (vk + 32));
    }

    if (vk >= '0' && vk <= '9') {
        static const char sh[] = ")!@#$%^&*(";
        return shift ? sh[vk - '0'] : (char)vk;
    }

    switch (vk) {
    case 0x08: return '\b';
    case 0x09: return '\t';
    case 0x0D: return '\r';
    case 0x1B: return 0x1B;
    case 0x20: return ' ';
    case 0xBA: return shift ? ':' : ';';
    case 0xBB: return shift ? '+' : '=';
    case 0xBC: return shift ? '<' : ',';
    case 0xBD: return shift ? '_' : '-';
    case 0xBE: return shift ? '>' : '.';
    case 0xBF: return shift ? '?' : '/';
    case 0xC0: return shift ? '~' : '`';
    case 0xDB: return shift ? '{' : '[';
    case 0xDC: return shift ? '|' : '\\';
    case 0xDD: return shift ? '}' : ']';
    case 0xDE: return shift ? '"' : '\'';
    case 0x6A: return '*';
    case 0x6B: return '+';
    case 0x6D: return '-';
    case 0x6E: return '.';
    case 0x6F: return '/';
    }

    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return (char)('0' + (vk - VK_NUMPAD0));
    }

    return 0;
}

u64 ToUnicodeEx(u64 *a)
{
    u32 vk = (u32)a[0];

    i32 cap = (i32)a[4];
    if (cap <= 0 || !uok(a[3], (u64)cap * 2, 1)) {
        return 0;
    }

    int shift = g_keydown[VK_SHIFT] != 0;

    if (a[2] && uok(a[2], 256, 0)) {
        const u8 *ks = (const u8 *)a[2];
        shift = ((ks[VK_SHIFT] | ks[VK_LSHIFT] | ks[VK_RSHIFT]) & 0x80) != 0;
    }

    char ch = vk_to_ascii_us(vk, shift);
    if (!ch) {
        return 0;
    }

    *(u16 *)a[3] = (u8)ch;
    return 1;
}

#define MAX_REG_MSG 128
typedef struct RegMsg {
    char name[96];
    u32 id;
} RegMsg;
static RegMsg s_reg_msgs[MAX_REG_MSG];
static u32 s_nreg_msgs;

static u64 register_window_msg(u64 p, int wide)
{
    char name[96];

    if (!p) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i64 n = w32_ucopy(p, wide, name, sizeof name);
    if (n == -1) {
        return fail(ERROR_NOACCESS);
    }

    if (n == 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    for (u32 i = 0; i < s_nreg_msgs; i++) {
        if (!kstricmp(s_reg_msgs[i].name, name)) {
            return s_reg_msgs[i].id;
        }
    }

    if (s_nreg_msgs >= MAX_REG_MSG) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    u32 id = 0xC000u + s_nreg_msgs;
    kstrlcpy(s_reg_msgs[s_nreg_msgs].name, name, sizeof s_reg_msgs[s_nreg_msgs].name);
    s_reg_msgs[s_nreg_msgs].id = id;
    s_nreg_msgs++;
    return id;
}

u64 RegisterWindowMessageA(u64 *a) { return register_window_msg(a[0], 0); }

u64 RegisterWindowMessageW(u64 *a) { return register_window_msg(a[0], 1); }

u64 MonitorFromWindow(u64 *a)
{
    (void)a;
    return H_MONITOR;
}

u64 MonitorFromPoint(u64 *a)
{
    (void)a;
    return H_MONITOR;
}

u64 MonitorFromRect(u64 *a)
{
    (void)a;
    return H_MONITOR;
}

static u64 get_monitor_info(u64 *a, int wide)
{
    if (!uok(a[1], sizeof(WinMonitorInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)a[1];
    if (cb < (u32)sizeof(WinMonitorInfo) || !uok(a[1], cb, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u8 mi[sizeof(WinMonitorInfoExW)];
    u32 n = cb > sizeof mi ? (u32)sizeof mi : cb;
    memset(mi, 0, sizeof mi);
    *(u32 *)(mi + 0) = cb;
    Rect mr = rect(0, 0, g_scr_w, g_scr_h);
    Rect wr = rect(0, 0, g_scr_w, g_scr_h > PANEL_H ? g_scr_h - PANEL_H : g_scr_h);
    memcpy(mi + 4, &mr, 16);
    memcpy(mi + 20, &wr, 16);
    *(u32 *)(mi + 36) = MONITORINFOF_PRIMARY;
    static const char dev[] = "\\\\.\\DISPLAY1";

    if (cb >= (wide ? (u32)sizeof(WinMonitorInfoExW) : (u32)sizeof(WinMonitorInfoExA))) {
        for (u32 i = 0; dev[i]; i++) {
            if (wide) {
                *(u16 *)(mi + (u32)WIN_OFF(WinMonitorInfoExW, device) + 2 * i) = (u8)dev[i];
            } else {
                mi[(u32)WIN_OFF(WinMonitorInfoExA, device) + i] = (u8)dev[i];
            }
        }
    }

    memcpy((void *)a[1], mi, n);
    return 1;
}

u64 GetMonitorInfoA(u64 *a) { return get_monitor_info(a, 0); }

u64 GetMonitorInfoW(u64 *a) { return get_monitor_info(a, 1); }

u64 EnumDisplayMonitors(u64 *a)
{
    if (!a[2]) {
        return 0;
    }

    Rect mr = rect(0, 0, g_scr_w, g_scr_h);

    u64 rc_va = proc_teb() + TEB_SCRATCH_RECT;
    if (!uok(rc_va, 16, 1)) {
        return 0;
    }

    memcpy((void *)rc_va, &mr, 16);
    user_call(a[2], H_MONITOR, 0, rc_va, a[3]);
    return 1;
}

/* EnumDisplaySettingsExW(dev, modeNum, lpDevMode, flags): DEVMODEW = 220 bytes */
u64 EnumDisplaySettingsExW(u64 *a)
{
    u32 mode = (u32)a[1];
    const GpuDisplayOps *disp = gpudev_display();
    u32 hz = disp->hz();

    if (mode != ENUM_CURRENT_SETTINGS && mode != ENUM_REGISTRY_SETTINGS) {
        u32 rates[16];

        int nr = disp->get_rates(rates, 16);
        if (nr <= 0 || mode >= (u32)nr) {
            return 0;
        }

        hz = rates[mode];
    }

    if (!uok(a[2], sizeof(WinDevModeW), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u8 dm[sizeof(WinDevModeW)];
    memset(dm, 0, sizeof dm);
    *(u16 *)(dm + WIN_OFF(WinDevModeW, size)) = (u16)sizeof(WinDevModeW); /* dmSize */
    *(u32 *)(dm + 72) = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    *(u32 *)(dm + 168) = 32;           /* dmBitsPerPel */
    *(u32 *)(dm + 172) = (u32)g_scr_w; /* dmPelsWidth */
    *(u32 *)(dm + 176) = (u32)g_scr_h; /* dmPelsHeight */
    *(u32 *)(dm + 184) = hz;           /* dmDisplayFrequency */
    memcpy((void *)a[2], dm, sizeof dm);
    return 1;
}

u64 ChangeDisplaySettingsExW(u64 *a)
{
    (void)a;
    return DISP_CHANGE_SUCCESSFUL;
}

void win32_broadcast_display_change(u32 w, u32 h)
{
    u64 lp = ((u64)(h & 0xFFFFu) << 16) | (u64)(w & 0xFFFFu);
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        Win *win = &g_wins[i];
        if (!win->used || win->destroying || win->is_child || !win->owner) {
            continue;
        }

        GuiProc *gp = (GuiProc *)win->owner->gui_state;
        if (!gp) {
            continue;
        }

        post_tid(gp, win->tid, hwnd_of(win), WM_DISPLAYCHANGE, 32u, lp, 0, Q_BACK);
    }
}

void fill_logfontw(u8 *lf, i32 height, i32 weight)
{
    static const char face[] = "Consolas";
    memset(lf, 0, sizeof(WinLogFontW));
    *(i32 *)(lf + 0) = height;  /* lfHeight */
    *(i32 *)(lf + 16) = weight; /* lfWeight */
    lf[WIN_OFF(WinLogFontW, char_set)] = DEFAULT_CHARSET;
    lf[WIN_OFF(WinLogFontW, pitch_and_family)] = FIXED_PITCH | FF_MODERN;
    for (int i = 0; face[i]; i++) {
        *(u16 *)(lf + WIN_OFF(WinLogFontW, face_name) + 2 * i) = (u8)face[i];
    }
}

static u64 sys_params_info(u64 *a)
{
    u32 action = (u32)a[0];
    if (action == SPI_GETWORKAREA) {
        Rect wr = rect(0, 0, g_scr_w, g_scr_h > PANEL_H ? g_scr_h - PANEL_H : g_scr_h);
        return put_rect(a[2], wr) ? 1 : fail(ERROR_NOACCESS);
    }

    if (action == SPI_GETWHEELSCROLLLINES) {
        if (!uok(a[2], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)a[2] = 3;
        return 1;
    }

    if (action == SPI_GETFONTSMOOTHING) {
        if (!uok(a[2], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)a[2] = 1;
        return 1;
    }

    if (action == SPI_GETICONTITLELOGFONT) {
        if (!uok(a[2], sizeof(WinLogFontW), 1)) {
            return fail(ERROR_NOACCESS);
        }

        fill_logfontw((u8 *)a[2], -14, FW_NORMAL);
        return 1;
    }

    if (action == SPI_GETNONCLIENTMETRICS) { /* 500 or 504 bytes */
        if (!uok(a[2], WIN_OFF(WinNonClientMetricsW, padded_border_width), 1)) {
            return fail(ERROR_NOACCESS);
        }

        u32 cb = *(const u32 *)a[2];
        if (cb < (u32)WIN_OFF(WinNonClientMetricsW, padded_border_width) ||
            cb > (u32)sizeof(WinNonClientMetricsW) || !uok(a[2], cb, 1)) {
            cb = (u32)WIN_OFF(WinNonClientMetricsW, padded_border_width);
        }

        u8 *m = (u8 *)a[2];
        memset(m, 0, cb);
        *(u32 *)(m + 0) = cb;
        *(i32 *)(m + 4) = WM_BORDER; /* iBorderWidth */
        *(i32 *)(m + 8) = 16;        /* iScrollWidth */
        *(i32 *)(m + 12) = 16;       /* iScrollHeight */
        *(i32 *)(m + 16) = 24;       /* iCaptionWidth */
        *(i32 *)(m + 20) = 24;       /* iCaptionHeight */
        fill_logfontw(m + WIN_OFF(WinNonClientMetricsW, caption_font), -14, FW_BOLD);
        *(i32 *)(m + 116) = 20; /* iSmCaptionWidth */
        *(i32 *)(m + 120) = 20; /* iSmCaptionHeight */
        fill_logfontw(m + WIN_OFF(WinNonClientMetricsW, sm_caption_font), -14, FW_NORMAL);
        WinNonClientMetricsW *metrics = (WinNonClientMetricsW *)m;
        metrics->menu_width = MENU_BAR_HEIGHT;
        metrics->menu_height = MENU_BAR_HEIGHT;
        fill_logfontw(m + WIN_OFF(WinNonClientMetricsW, menu_font), -14, FW_NORMAL);
        fill_logfontw(m + WIN_OFF(WinNonClientMetricsW, status_font), -14, FW_NORMAL);
        fill_logfontw(m + WIN_OFF(WinNonClientMetricsW, message_font), -14, FW_NORMAL);
        return 1;
    }

    return 0;
}

u64 SystemParametersInfoA(u64 *a) { return sys_params_info(a); }

u64 SystemParametersInfoW(u64 *a) { return sys_params_info(a); }

/* MsgWaitForMultipleObjectsEx(nCount, pHandles, dwMilliseconds, dwWakeMask, dwFlags).
   With handles it blocks in sync_block_msg_wait(): a change of any object of
   the process and a message posted to it (gp_wake) end the block; it does not
   poll. Any result of the handle check except WAIT_TIMEOUT (an object, an
   abandoned mutex, WAIT_FAILED for a bad handle) is returned as it is. */
u64 MsgWaitForMultipleObjectsEx(u64 *a)
{
    u32 n = (u32)a[0], ms = (u32)a[2];
    GuiProc *gp = gp_get();
    Msg dm;
    u64 hs[MAXIMUM_WAIT_OBJECTS];

    if (n > MAXIMUM_WAIT_OBJECTS) {
        w32_set_err(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }

    if (n > 0) {
        if (!uok(a[1], 8ull * n, 0)) {
            w32_set_err(ERROR_NOACCESS);
            return WAIT_FAILED;
        }

        memcpy(hs, (const void *)a[1], 8ull * n);

        u64 wr = sync_poll_any(hs, n);
        if (wr != WAIT_TIMEOUT) {
            return wr;
        }
    }

    if (gp && (msg_next(gp, 0, 0, 0, 0, &dm) || gp_has_pos_dirty(gp, g_thread->tid))) {
        return n;
    }

    if (!ms) {
        return WAIT_TIMEOUT;
    }

    u64 tick_us = 1000000ull / HZ;
    u64 end_us = (ms == INFINITE) ? ~0ull : (time_us() + (u64)ms * 1000ull);
    for (;;) {
        if (n > 0) {
            u64 wr = sync_poll_any(hs, n);
            if (wr != WAIT_TIMEOUT) {
                return wr;
            }
        }

        if (gp && (msg_next(gp, 0, 0, 0, 0, &dm) || gp_has_pos_dirty(gp, g_thread->tid))) {
            return n;
        }

        u64 now = time_us();
        if (now >= end_us) {
            return WAIT_TIMEOUT;
        }

        u64 tw = gp ? timer_wait(gp) : 0;

        u64 rem = (end_us == ~0ull) ? tw : ((end_us - now + tick_us - 1) / tick_us);
        if (tw && (!rem || tw < rem)) {
            rem = tw;
        }

        if (n > 0) {
            sync_block_msg_wait(hs, n, rem);
        } else {
            sched_block(gp ? (void *)gp : (void *)&g_ticks, rem);
        }

        proc_check_kill();
    }
}

u64 GetFocus(u64 *a)
{
    (void)a;
    GuiProc *gp = gp_cur();

    u64 top = focus_hwnd(1);
    if (!top) {
        return 0;
    }

    if (gp && gp->focus_hwnd) {
        Win *fw = win_mine(gp->focus_hwnd);

        Win *tw = win_get(top);
        if (fw && (fw == tw || win_is_descendant(fw, tw))) {
            return gp->focus_hwnd;
        }
    }

    return top;
}

u64 GetForegroundWindow(u64 *a)
{
    (void)a;
    return focus_hwnd(0);
}

u64 SetFocus(u64 *a)
{
    GuiProc *gp = gp_get();
    u64 old = GetFocus(a);

    if (!a[0]) {
        if (gp) {
            gp->focus_hwnd = 0;
        }

        return old;
    }

    Win *w = win_live(a[0]);
    if (!w || !gp) {
        return 0;
    }

    Win *root = win_root(w);
    if (root && root->wm) {
        wm_focus(root->wm);
    }

    if (old != a[0]) {
        Win *ow = old ? win_mine(old) : NULL;
        gp->focus_hwnd = a[0];

        if (ow) {
            win_call_proc(ow, WM_KILLFOCUS, a[0], 0, 1);

            if (ow->builtin_ctrl) {
                invalidate(ow, win_client(ow), 1);
            }
        }

        if (w->used) {
            win_call_proc(w, WM_SETFOCUS, old, 0, 1);

            if (w->builtin_ctrl) {
                invalidate(w, win_client(w), 1);
            }
        }
    }

    return old;
}

u64 SetForegroundWindow(u64 *a)
{
    Win *w = win_live(a[0]);
    if (!w) {
        return 0;
    }

    Win *root = win_root(w);
    if (root && root->wm) {
        wm_focus(root->wm);
    }

    return 1;
}

u64 IsWindow(u64 *a) { return a[0] == HWND_DESKTOP_WIN || win_get(a[0]) != NULL; }

u64 IsWindowVisible(u64 *a)
{
    if (a[0] == HWND_DESKTOP_WIN) {
        return 1;
    }

    Win *w = win_get(a[0]);
    return w && win_visible_tree(w);
}

/* The window manager captures the mouse by itself while a button is held,
   and draws the only cursor there is. */
u64 SetCapture(u64 *a)
{
    GuiProc *gp = gp_get();
    if (!gp) {
        return 0;
    }

    u64 old = gp->capture_hwnd;
    Win *nw = win_mine(a[0]);
    u64 nh = nw ? a[0] : 0;
    gp->capture_hwnd = nh;

    Win *root = nw ? win_root(nw) : NULL;
    if (root && root->wm) {
        wm_set_app_capture(root->wm);
    } else {
        wm_clear_app_capture(g_proc);
    }

    if (old && old != nh) {
        Win *ow = win_mine(old);
        if (ow && !IS_BUILTIN_PROC(ow->wndproc)) {
            win_call_proc(ow, WM_CAPTURECHANGED, 0, nh, 1);
        }
    }

    return old;
}

u64 ReleaseCapture(u64 *a)
{
    (void)a;

    GuiProc *gp = gp_cur();
    if (gp) {
        gp->capture_hwnd = 0;
    }

    wm_clear_app_capture(g_proc);
    return 1;
}

u64 SetCursor(u64 *a) { return H_CURSOR; }

u64 LoadCursorA(u64 *a) { return H_CURSOR; }

u64 LoadCursorW(u64 *a) { return H_CURSOR; }

/* There is no sound output. The function is documented to report that the sound was requested. */
u64 MessageBeep(u64 *a) { return 1; }

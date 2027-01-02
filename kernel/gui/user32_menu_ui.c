/* user32_menu_ui.c -- user32.dll: window menu bar layout/painting, popup menu rendering,
 * and floating popup menu tracking (TrackPopupMenu / TrackPopupMenuEx).
 */
#include "gui32_int.h"

enum {
    MENU_BAR_PAD_X = 8,
    MENU_BAR_START_X = 4,
    MENU_DRAW_TEXT_CAPACITY = 128,
    MENU_POPUP_PAD_X = 4,
    MENU_POPUP_PAD_Y = 4,
    MENU_POPUP_GUTTER_WIDTH = 22,
    MENU_POPUP_ARROW_WIDTH = 18,
    MENU_POPUP_SHORTCUT_GAP = 16,
    MENU_POPUP_ROW_HEIGHT = 24,
    MENU_POPUP_SEPARATOR_HEIGHT = 9,
    MENU_POPUP_MIN_WIDTH = 120,
    MENU_POPUP_MAX_WIDTH = 420,
    MENU_POPUP_ARROW_HALF = 3,
    MENU_POPUP_DOT_RADIUS = 2,
    MENU_CHECK_SHORT_STEPS = 3,
    MENU_CHECK_LONG_STEPS = 5,
    MENU_CHECK_STROKE_THICKNESS = 2,
    MENU_CHECK_LEFT_OFFSET = 3,
    MENU_CHECK_MIDDLE_OFFSET = 2,
    MENU_SEPARATOR_INSET_X = 2,
    MENU_ARROW_RIGHT_INSET = 6,
    MENU_BAR_BACKGROUND_COLOR = 0xF4F5F8u,
    MENU_BAR_BORDER_COLOR = 0xDCE0E8u,
    MENU_BAR_HOVER_COLOR = 0xDCE4F2u,
    MENU_BAR_ACTIVE_COLOR = 0xCBD8F0u,
    MENU_BAR_TEXT_COLOR = 0x1E202Eu,
    MENU_BAR_DISABLED_COLOR = 0x8C8FA1u,
    MENU_POPUP_BACKGROUND_COLOR = 0xFFFFFFu,
    MENU_POPUP_BORDER_COLOR = 0xB8BECCu,
    MENU_POPUP_HOVER_COLOR = 0x3B82F6u,
    MENU_POPUP_HOVER_TEXT_COLOR = 0xFFFFFFu,
    MENU_POPUP_SEPARATOR_COLOR = 0xDCE0E8u,
    MENU_POPUP_SHORTCUT_COLOR = 0x6C6F85u,
    MENU_BAR_FLAG_FOCUSED = 1u,
    MENU_BAR_FLAG_ITEM_FOCUSED = 2u,
};

/* ------------------------------------------- Window menu bar geometry */

i32 menu_bar_height(const Win *window)
{
    if (!window || window->is_child || window->msg_only || !window->wm || window->menu == 0u) {
        return 0;
    }

    if (window->wm->flags & WF_CUSTOM_FRAME) {
        return 0;
    }

    Rect surface_rect = wm_client_rect(window->wm);

    if ((surface_rect.y1 - surface_rect.y0) <= MENU_BAR_HEIGHT) {
        return 0;
    }

    return MENU_BAR_HEIGHT;
}

static i32 menu_bar_item_width(const MenuObject *menu, const MenuItemObject *item, char *label_out,
                               usize label_capacity)
{
    char local_label[MENU_DRAW_TEXT_CAPACITY];
    char *target = label_out ? label_out : local_label;
    usize target_capacity = label_out ? label_capacity : sizeof local_label;
    menu_format_label(menu_item_text(menu, item), target, target_capacity, NULL, 0u, NULL);
    return gfx_text_w(&font_ui, target, -1) + 2 * MENU_BAR_PAD_X;
}

static int menu_bar_item_rect(GuiProc *gui_process, const Win *window, u32 target_index,
                              Rect *rect_out)
{
    MenuObject *menu = menu_get(gui_process, window->menu);
    i32 bar_height = menu_bar_height(window);

    if (!menu || bar_height <= 0 || target_index >= menu->count) {
        return 0;
    }

    i32 cursor_x = MENU_BAR_START_X;

    for (u32 i = 0; i <= target_index; i++) {
        i32 item_width = menu_bar_item_width(menu, &menu->items[i], NULL, 0u);

        if (i == target_index) {
            *rect_out = rect(cursor_x, 0, cursor_x + item_width, bar_height - 1);
            return 1;
        }

        cursor_x += item_width;
    }

    return 0;
}

static i32 menu_bar_hit_test(GuiProc *gui_process, const Win *window, i32 local_x, i32 local_y)
{
    i32 bar_height = menu_bar_height(window);

    if (bar_height <= 0 || local_y < 0 || local_y >= bar_height) {
        return -1;
    }

    MenuObject *menu = menu_get(gui_process, window->menu);

    if (!menu) {
        return -1;
    }

    i32 cursor_x = MENU_BAR_START_X;

    for (u32 i = 0; i < menu->count; i++) {
        i32 item_width = menu_bar_item_width(menu, &menu->items[i], NULL, 0u);

        if (local_x >= cursor_x && local_x < cursor_x + item_width) {
            return (i32)i;
        }

        cursor_x += item_width;
    }

    return -1;
}

void win_paint_menu_bar(Win *window)
{
    if (!window || !window->used || !window->owner || !window->owner->gui_state) {
        return;
    }

    i32 bar_height = menu_bar_height(window);

    if (bar_height <= 0 || !window->wm) {
        window->menu_bar_dirty = 0;
        return;
    }

    GuiProc *gui_process = window->owner->gui_state;
    MenuObject *menu = menu_get(gui_process, window->menu);

    if (!menu) {
        window->menu_bar_dirty = 0;
        return;
    }

    Surface surface = wm_client(window->wm);

    if (!surface.px || surface.w <= 0 || surface.h < bar_height) {
        return;
    }

    Rect bar_rect = rect(0, 0, surface.w, bar_height);
    gfx_fill(&surface, &bar_rect, bar_rect, MENU_BAR_BACKGROUND_COLOR);
    gfx_fill(&surface, &bar_rect, rect(0, bar_height - 1, surface.w, bar_height),
             MENU_BAR_BORDER_COLOR);

    i32 active_index = -1;

    if (gui_process->menu_session.active && gui_process->menu_session.bar_menu == window->menu &&
        gui_process->menu_session.owner_hwnd == hwnd_of(window)) {
        active_index = gui_process->menu_session.bar_active_index;
    }

    i32 cursor_x = MENU_BAR_START_X;
    char label[MENU_DRAW_TEXT_CAPACITY];

    for (u32 i = 0; i < menu->count; i++) {
        const MenuItemObject *item = &menu->items[i];
        i32 item_width = menu_bar_item_width(menu, item, label, sizeof label);
        Rect item_rect = rect(cursor_x, 0, cursor_x + item_width, bar_height - 1);

        if ((i32)i == active_index || (item->state & MFS_HILITE)) {
            gfx_fill(&surface, &bar_rect, item_rect, MENU_BAR_ACTIVE_COLOR);
        } else if ((i32)i == window->menu_bar_hover && !menu_item_is_disabled(item)) {
            gfx_fill(&surface, &bar_rect, item_rect, MENU_BAR_HOVER_COLOR);
        }

        u32 text_color =
            menu_item_is_disabled(item) ? MENU_BAR_DISABLED_COLOR : MENU_BAR_TEXT_COLOR;
        i32 text_y = (bar_height - font_ui.height) / 2;
        gfx_text(&surface, &bar_rect, cursor_x + MENU_BAR_PAD_X, text_y, &font_ui, label, -1,
                 text_color, -1);
        cursor_x += item_width;
    }

    window->menu_bar_dirty = 0;
    wm_damage(window->wm, bar_rect);
}

void win_paint_menu_bar_if_dirty(Win *window)
{
    if (window && window->menu_bar_dirty) {
        win_paint_menu_bar(window);
    }
}

/* ------------------------------------------- Popup menu rendering */

static i32 menu_popup_item_height(const MenuItemObject *item)
{
    return menu_item_is_separator(item) ? MENU_POPUP_SEPARATOR_HEIGHT : MENU_POPUP_ROW_HEIGHT;
}

static void menu_popup_measure(const MenuObject *menu, i32 *width_out, i32 *height_out)
{
    i32 max_label = 0;
    i32 max_shortcut = 0;
    i32 total_height = 2 * MENU_POPUP_PAD_Y;
    char label[MENU_DRAW_TEXT_CAPACITY];
    char shortcut[MENU_DRAW_TEXT_CAPACITY];

    for (u32 i = 0; i < menu->count; i++) {
        const MenuItemObject *item = &menu->items[i];
        total_height += menu_popup_item_height(item);

        if (menu_item_is_separator(item)) {
            continue;
        }

        const Font *row_font = (item->state & MFS_DEFAULT) ? &font_ui_bold : &font_ui;
        menu_format_label(menu_item_text(menu, item), label, sizeof label, shortcut,
                          sizeof shortcut, NULL);
        i32 label_width = gfx_text_w(row_font, label, -1);

        if (label_width > max_label) {
            max_label = label_width;
        }

        if (shortcut[0] != '\0') {
            i32 shortcut_width = gfx_text_w(&font_ui, shortcut, -1);

            if (shortcut_width > max_shortcut) {
                max_shortcut = shortcut_width;
            }
        }
    }

    i32 total_width =
        2 * MENU_POPUP_PAD_X + MENU_POPUP_GUTTER_WIDTH + max_label + MENU_POPUP_ARROW_WIDTH;

    if (max_shortcut > 0) {
        total_width += MENU_POPUP_SHORTCUT_GAP + max_shortcut;
    }

    if (total_width < MENU_POPUP_MIN_WIDTH) {
        total_width = MENU_POPUP_MIN_WIDTH;
    }

    if (total_width > MENU_POPUP_MAX_WIDTH) {
        total_width = MENU_POPUP_MAX_WIDTH;
    }

    if (menu->count == 0u) {
        total_height += MENU_POPUP_ROW_HEIGHT;
    }

    *width_out = total_width;
    *height_out = total_height;
}

static i32 menu_popup_hit_test(const MenuObject *menu, i32 local_y)
{
    i32 row_y = MENU_POPUP_PAD_Y;

    for (u32 i = 0; i < menu->count; i++) {
        i32 row_height = menu_popup_item_height(&menu->items[i]);

        if (local_y >= row_y && local_y < row_y + row_height) {
            return menu_item_is_separator(&menu->items[i]) ? -1 : (i32)i;
        }

        row_y += row_height;
    }

    return -1;
}

static i32 menu_popup_item_top(const MenuObject *menu, u32 index)
{
    i32 row_y = MENU_POPUP_PAD_Y;

    for (u32 i = 0; i < index && i < menu->count; i++) {
        row_y += menu_popup_item_height(&menu->items[i]);
    }

    return row_y;
}

static void menu_draw_submenu_arrow(Surface *surface, const Rect *clip, i32 right_x, i32 center_y,
                                    u32 color)
{
    for (i32 step = 0; step <= MENU_POPUP_ARROW_HALF; step++) {
        Rect span =
            rect(right_x - MENU_POPUP_ARROW_HALF + step, center_y - (MENU_POPUP_ARROW_HALF - step),
                 right_x - MENU_POPUP_ARROW_HALF + step + 1,
                 center_y + (MENU_POPUP_ARROW_HALF - step) + 1);
        gfx_fill(surface, clip, span, color);
    }
}

static void menu_draw_checkmark(Surface *surface, const Rect *clip, i32 center_x, i32 center_y,
                                int is_radio, u32 color)
{
    if (is_radio) {
        Rect dot = rect(center_x - MENU_POPUP_DOT_RADIUS, center_y - MENU_POPUP_DOT_RADIUS,
                        center_x + MENU_POPUP_DOT_RADIUS + 1, center_y + MENU_POPUP_DOT_RADIUS + 1);
        gfx_fill(surface, clip, dot, color);
        return;
    }

    for (i32 step = 0; step < MENU_CHECK_SHORT_STEPS; step++) {
        gfx_fill(surface, clip,
                 rect(center_x - MENU_CHECK_LEFT_OFFSET + step, center_y + step,
                      center_x - MENU_CHECK_LEFT_OFFSET + step + 1,
                      center_y + step + MENU_CHECK_STROKE_THICKNESS),
                 color);
    }

    for (i32 step = 0; step < MENU_CHECK_LONG_STEPS; step++) {
        gfx_fill(surface, clip,
                 rect(center_x - 1 + step, center_y + MENU_CHECK_MIDDLE_OFFSET - step,
                      center_x + step,
                      center_y + MENU_CHECK_MIDDLE_OFFSET + MENU_CHECK_STROKE_THICKNESS - step),
                 color);
    }
}

static void menu_popup_draw_separator(Surface *surface, const Rect *clip, i32 row_y)
{
    i32 line_y = row_y + MENU_POPUP_SEPARATOR_HEIGHT / 2;
    gfx_fill(surface, clip,
             rect(MENU_POPUP_PAD_X + MENU_SEPARATOR_INSET_X, line_y,
                  surface->w - MENU_POPUP_PAD_X - MENU_SEPARATOR_INSET_X, line_y + 1),
             MENU_POPUP_SEPARATOR_COLOR);
}

static void menu_popup_draw_item(Surface *surface, const Rect *clip, const MenuObject *menu,
                                 const MenuItemObject *item, i32 row_y, int hovered_slot)
{
    int disabled = menu_item_is_disabled(item);
    int hovered = hovered_slot && !disabled;
    Rect row_rect =
        rect(MENU_POPUP_PAD_X, row_y, surface->w - MENU_POPUP_PAD_X, row_y + MENU_POPUP_ROW_HEIGHT);

    if (hovered) {
        gfx_fill(surface, clip, row_rect, MENU_POPUP_HOVER_COLOR);
    }

    u32 text_color = MENU_BAR_TEXT_COLOR;

    if (hovered) {
        text_color = MENU_POPUP_HOVER_TEXT_COLOR;
    } else if (disabled) {
        text_color = MENU_BAR_DISABLED_COLOR;
    }

    if (item->state & MFS_CHECKED) {
        menu_draw_checkmark(surface, clip, MENU_POPUP_PAD_X + MENU_POPUP_GUTTER_WIDTH / 2,
                            row_y + MENU_POPUP_ROW_HEIGHT / 2, (item->type & MFT_RADIOCHECK) != 0u,
                            text_color);
    }

    char label[MENU_DRAW_TEXT_CAPACITY];
    char shortcut[MENU_DRAW_TEXT_CAPACITY];
    const Font *row_font = (item->state & MFS_DEFAULT) ? &font_ui_bold : &font_ui;
    menu_format_label(menu_item_text(menu, item), label, sizeof label, shortcut, sizeof shortcut,
                      NULL);
    i32 text_y = row_y + (MENU_POPUP_ROW_HEIGHT - row_font->height) / 2;
    gfx_text(surface, clip, MENU_POPUP_PAD_X + MENU_POPUP_GUTTER_WIDTH, text_y, row_font, label, -1,
             text_color, -1);

    if (shortcut[0] != '\0') {
        i32 shortcut_width = gfx_text_w(&font_ui, shortcut, -1);
        u32 shortcut_color = MENU_POPUP_SHORTCUT_COLOR;

        if (hovered) {
            shortcut_color = MENU_POPUP_HOVER_TEXT_COLOR;
        } else if (disabled) {
            shortcut_color = MENU_BAR_DISABLED_COLOR;
        }

        gfx_text(surface, clip,
                 surface->w - MENU_POPUP_PAD_X - MENU_POPUP_ARROW_WIDTH - shortcut_width, text_y,
                 &font_ui, shortcut, -1, shortcut_color, -1);
    }

    if (item->submenu != 0u) {
        menu_draw_submenu_arrow(surface, clip,
                                surface->w - MENU_POPUP_PAD_X - MENU_ARROW_RIGHT_INSET,
                                row_y + MENU_POPUP_ROW_HEIGHT / 2, text_color);
    }
}

static void menu_popup_draw(GuiProc *gui_process, MenuPopupLevel *level)
{
    if (!level || !level->wm_window) {
        return;
    }

    MenuObject *menu = menu_get(gui_process, level->hmenu);

    if (!menu) {
        return;
    }

    Surface surface = wm_client(level->wm_window);

    if (!surface.px || surface.w <= 0 || surface.h <= 0) {
        return;
    }

    Rect full = rect(0, 0, surface.w, surface.h);
    gfx_fill(&surface, &full, full, MENU_POPUP_BACKGROUND_COLOR);
    gfx_frame(&surface, &full, full, MENU_POPUP_BORDER_COLOR);

    i32 row_y = MENU_POPUP_PAD_Y;

    for (u32 i = 0; i < menu->count; i++) {
        const MenuItemObject *item = &menu->items[i];

        if (menu_item_is_separator(item)) {
            menu_popup_draw_separator(&surface, &full, row_y);
            row_y += MENU_POPUP_SEPARATOR_HEIGHT;
            continue;
        }

        menu_popup_draw_item(&surface, &full, menu, item, row_y, (i32)i == level->hover_index);
        row_y += MENU_POPUP_ROW_HEIGHT;
    }

    wm_damage(level->wm_window, full);
}

/* ------------------------------------------- Popup menu modal session */

static int menu_session_find_level(const MenuPopupSession *session, const Window *wm_window)
{
    for (int i = 0; i < session->depth; i++) {
        if (session->levels[i].wm_window == wm_window) {
            return i;
        }
    }

    return -1;
}

static int menu_find_mnemonic(const MenuObject *menu, char wanted_character)
{
    u16 wanted = char_case_u16((u16)(u8)wanted_character, 1);
    char label[MENU_DRAW_TEXT_CAPACITY];

    for (u32 i = 0; i < menu->count; i++) {
        char mnemonic = '\0';
        menu_format_label(menu_item_text(menu, &menu->items[i]), label, sizeof label, NULL, 0u,
                          &mnemonic);

        if (mnemonic != '\0' && char_case_u16((u16)(u8)mnemonic, 1) == wanted) {
            return (int)i;
        }
    }

    return -1;
}

static int menu_popup_step_hover(const MenuObject *menu, i32 current, i32 delta)
{
    if (!menu || menu->count == 0u) {
        return -1;
    }

    i32 count = (i32)menu->count;
    i32 index = 0;

    if (current < 0) {
        index = (delta > 0) ? 0 : count - 1;
    } else {
        index = (current + delta + count) % count;
    }

    for (i32 step = 0; step < count; step++) {
        if (!menu_item_is_separator(&menu->items[index])) {
            return index;
        }

        index = (index + delta + count) % count;
    }

    return -1;
}

static void menu_popup_activate_item(MenuPopupSession *session, const MenuObject *menu,
                                     int level_index, i32 item_index)
{
    if (item_index < 0 || (u32)item_index >= menu->count) {
        return;
    }

    const MenuItemObject *item = &menu->items[item_index];

    if (menu_item_is_separator(item) || menu_item_is_disabled(item)) {
        return;
    }

    if (item->submenu != 0u) {
        session->pending_open_level = level_index;
        session->pending_open_item = item_index;
        sched_wake(session);
        return;
    }

    session->selected_command = item->id;
    session->done = 1;
    sched_wake(session);
}

static void menu_session_cancel(MenuPopupSession *session)
{
    session->cancelled = 1;
    session->done = 1;
    sched_wake(session);
}

static void menu_session_request_bar_item(MenuPopupSession *session, int bar_index, int activate)
{
    session->pending_bar_index = bar_index;
    session->pending_bar_activate = activate;
    sched_wake(session);
}

static void menu_session_step_bar(GuiProc *gui_process, MenuPopupSession *session, int delta)
{
    if (session->bar_menu == 0u) {
        return;
    }

    MenuObject *bar = menu_get(gui_process, session->bar_menu);

    if (bar && bar->count > 0u) {
        int count = (int)bar->count;
        int next_index = (session->bar_active_index + delta + count) % count;
        menu_session_request_bar_item(session, next_index, 0);
    }
}

static void menu_popup_handle_right_key(GuiProc *gui_process, MenuPopupSession *session,
                                        const MenuObject *menu, int level_index, i32 hover_index)
{
    if (hover_index >= 0 && (u32)hover_index < menu->count &&
        menu->items[hover_index].submenu != 0u &&
        !menu_item_is_disabled(&menu->items[hover_index])) {
        session->pending_open_level = level_index;
        session->pending_open_item = hover_index;
        sched_wake(session);
        return;
    }

    menu_session_step_bar(gui_process, session, 1);
}

static void menu_popup_handle_left_key(GuiProc *gui_process, MenuPopupSession *session)
{
    if (session->depth > 1) {
        session->pending_close_above = session->depth - 2;
        sched_wake(session);
        return;
    }

    menu_session_step_bar(gui_process, session, -1);
}

static void menu_popup_handle_mnemonic(MenuPopupSession *session, const MenuObject *menu,
                                       int level_index, char key_char)
{
    int match = menu_find_mnemonic(menu, key_char);

    if (match >= 0) {
        menu_popup_activate_item(session, menu, level_index, (i32)match);
    }
}

static void menu_popup_handle_key(GuiProc *gui_process, MenuPopupSession *session, int level_index,
                                  const WmEvent *event)
{
    if (!event->down) {
        return;
    }

    MenuPopupLevel *level = &session->levels[level_index];
    MenuObject *menu = menu_get(gui_process, level->hmenu);

    if (!menu) {
        return;
    }

    if ((event->vk == VK_MENU || event->vk == VK_F10) && !event->repeat) {
        menu_session_cancel(session);
        return;
    }

    if (event->vk == VK_ESCAPE) {
        if (session->depth > 1) {
            session->pending_close_above = session->depth - 2;
        } else {
            session->cancelled = 1;
            session->done = 1;
        }

        sched_wake(session);
        return;
    }

    if (event->vk == VK_UP || event->vk == VK_DOWN) {
        i32 delta = (event->vk == VK_DOWN) ? 1 : -1;
        level->hover_index = menu_popup_step_hover(menu, level->hover_index, delta);
        menu_popup_draw(gui_process, level);
        return;
    }

    if (event->vk == VK_RETURN) {
        menu_popup_activate_item(session, menu, level_index, level->hover_index);
        return;
    }

    if (event->vk == VK_RIGHT) {
        menu_popup_handle_right_key(gui_process, session, menu, level_index, level->hover_index);
        return;
    }

    if (event->vk == VK_LEFT) {
        menu_popup_handle_left_key(gui_process, session);
        return;
    }

    if (event->ch != 0u) {
        menu_popup_handle_mnemonic(session, menu, level_index, (char)event->ch);
    }
}

static void menu_popup_event(Window *wm_window, const WmEvent *event)
{
    GuiProc *gui_process = wm_window->user;

    if (!gui_process) {
        return;
    }

    MenuPopupSession *session = &gui_process->menu_session;

    if (!session->active) {
        return;
    }

    int level_index = menu_session_find_level(session, wm_window);

    if (level_index < 0) {
        return;
    }

    MenuPopupLevel *level = &session->levels[level_index];
    MenuObject *menu = menu_get(gui_process, level->hmenu);

    if (event->type == WE_DESTROY) {
        level->wm_window = NULL;
        menu_session_cancel(session);
        return;
    }

    if (event->type == WE_FOCUS && !event->down) {
        if (session->suppress_focus_close) {
            return;
        }

        Window *focused = wm_focused();

        if (focused && menu_session_find_level(session, focused) >= 0) {
            return;
        }

        menu_session_cancel(session);
        return;
    }

    if (!menu) {
        return;
    }

    if (event->type == WE_MOUSE_MOVE) {
        i32 hit = menu_popup_hit_test(menu, event->y);

        if (hit != level->hover_index) {
            level->hover_index = hit;
            menu_popup_draw(gui_process, level);

            if (level_index + 1 < session->depth) {
                session->pending_close_above = level_index;
                sched_wake(session);
            }

            if (hit >= 0 && (u32)hit < menu->count && menu->items[hit].submenu != 0u &&
                !menu_item_is_disabled(&menu->items[hit])) {
                session->pending_open_level = level_index;
                session->pending_open_item = hit;
                sched_wake(session);
            }
        }

        return;
    }

    if (event->type == WE_MOUSE_LEAVE) {
        if (level_index == session->depth - 1 && level->hover_index >= 0) {
            level->hover_index = -1;
            menu_popup_draw(gui_process, level);
        }

        return;
    }

    if (event->type == WE_MOUSE_DOWN || event->type == WE_MOUSE_UP) {
        int allow_right = (session->flags & TPM_RIGHTBUTTON) != 0u;
        int button_ok = (event->button == MOUSE_BUTTON_LEFT) ||
                        (allow_right && event->button == MOUSE_BUTTON_RIGHT);

        if (!button_ok) {
            return;
        }

        if (event->type == WE_MOUSE_UP) {
            i32 hit = menu_popup_hit_test(menu, event->y);
            menu_popup_activate_item(session, menu, level_index, hit);
        }

        return;
    }

    if (event->type == WE_KEY) {
        menu_popup_handle_key(gui_process, session, level_index, event);
    }
}

static void menu_session_close_above(MenuPopupSession *session, int keep_level)
{
    session->suppress_focus_close = 1;

    while (session->depth - 1 > keep_level) {
        session->depth--;
        Window *popup = session->levels[session->depth].wm_window;
        session->levels[session->depth].wm_window = NULL;

        if (popup && popup->used) {
            wm_destroy(popup);
        }
    }

    if (session->depth > 0 && session->levels[session->depth - 1].wm_window) {
        wm_focus(session->levels[session->depth - 1].wm_window);
    }

    session->suppress_focus_close = 0;
}

static int menu_owner_is_alive(const Win *owner, u32 owner_serial)
{
    return owner->used && owner->serial == owner_serial;
}

static int menu_notify_init_popup(const MenuPopupSession *session, Win *owner, u32 owner_serial,
                                  u64 menu_handle, u32 parent_item_index)
{
    if (!menu_owner_is_alive(owner, owner_serial)) {
        return 0;
    }

    if (session->flags & TPM_NONOTIFY) {
        return 1;
    }

    u64 init_lparam = (u64)(parent_item_index & MENU_WORD_MASK);
    win_call_proc(owner, WM_INITMENUPOPUP, menu_handle, init_lparam, 1);
    return menu_owner_is_alive(owner, owner_serial);
}

static void menu_popup_place(i32 anchor_x, i32 anchor_y, i32 popup_width, i32 popup_height,
                             u32 align_flags, i32 *pos_x_out, i32 *pos_y_out)
{
    i32 pos_x = anchor_x;
    i32 pos_y = anchor_y;

    if (align_flags & TPM_RIGHTALIGN) {
        pos_x -= popup_width;
    } else if (align_flags & TPM_CENTERALIGN) {
        pos_x -= popup_width / 2;
    }

    if (align_flags & TPM_BOTTOMALIGN) {
        pos_y -= popup_height;
    } else if (align_flags & TPM_VCENTERALIGN) {
        pos_y -= popup_height / 2;
    }

    i32 max_x = g_scr_w - popup_width;
    i32 max_y = (g_scr_h > PANEL_H ? g_scr_h - PANEL_H : g_scr_h) - popup_height;

    if (pos_x > max_x) {
        pos_x = max_x;
    }

    if (pos_x < 0) {
        pos_x = 0;
    }

    if (pos_y > max_y) {
        pos_y = max_y;
    }

    if (pos_y < 0) {
        pos_y = 0;
    }

    *pos_x_out = pos_x;
    *pos_y_out = pos_y;
}

static int menu_session_open_level(GuiProc *gui_process, Win *owner, u32 owner_serial,
                                   u64 menu_handle, i32 anchor_x, i32 anchor_y, u32 align_flags,
                                   u32 parent_item_index)
{
    MenuPopupSession *session = &gui_process->menu_session;

    if (session->depth >= MENU_POPUP_MAX_DEPTH) {
        return 0;
    }

    if (!menu_notify_init_popup(session, owner, owner_serial, menu_handle, parent_item_index)) {
        return 0;
    }

    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return 0;
    }

    i32 popup_width = 0;
    i32 popup_height = 0;
    menu_popup_measure(menu, &popup_width, &popup_height);

    i32 pos_x = 0;
    i32 pos_y = 0;
    menu_popup_place(anchor_x, anchor_y, popup_width, popup_height, align_flags, &pos_x, &pos_y);

    session->suppress_focus_close = 1;
    Window *popup =
        wm_create("", pos_x, pos_y, popup_width, popup_height, WF_POPUP | WF_TOPMOST | WF_NOLIST,
                  menu_popup_event, gui_process, gui_process->owner);

    if (!popup) {
        session->suppress_focus_close = 0;
        return 0;
    }

    MenuPopupLevel *level = &session->levels[session->depth++];
    memset(level, 0, sizeof *level);
    level->wm_window = popup;
    level->hmenu = menu_handle;
    level->x = pos_x;
    level->y = pos_y;
    level->width = popup_width;
    level->height = popup_height;
    level->hover_index = -1;

    menu_popup_draw(gui_process, level);
    wm_show(popup, 1);
    wm_focus(popup);
    session->suppress_focus_close = 0;
    session->opened = 1;
    return 1;
}

static void menu_session_focus_owner_bar(MenuPopupSession *session, Win *owner)
{
    session->suppress_focus_close = 1;

    if (owner->wm && owner->wm->visible) {
        wm_focus(owner->wm);
    }

    session->suppress_focus_close = 0;
}

static int menu_session_open_bar_index(GuiProc *gui_process, Win *owner, u32 owner_serial,
                                       int bar_index, int activate_leaf)
{
    MenuPopupSession *session = &gui_process->menu_session;
    MenuObject *bar = menu_get(gui_process, session->bar_menu);

    if (!bar || bar_index < 0 || (u32)bar_index >= bar->count) {
        return 0;
    }

    menu_session_close_above(session, -1);
    session->bar_active_index = bar_index;
    win_paint_menu_bar(owner);

    const MenuItemObject *item = &bar->items[bar_index];
    int disabled = menu_item_is_disabled(item);

    if (!disabled && item->submenu == 0u && activate_leaf) {
        session->opened = 1;
        session->selected_command = item->id;
        session->done = 1;
        return 1;
    }

    if (disabled || item->submenu == 0u || (session->bar_focus_only && !activate_leaf)) {
        session->opened = 1;
        menu_session_focus_owner_bar(session, owner);
        return 1;
    }

    session->bar_focus_only = 0;
    Rect item_rect;

    if (!menu_bar_item_rect(gui_process, owner, (u32)bar_index, &item_rect) || !owner->wm) {
        return 0;
    }

    Rect surface_screen = wm_client_rect(owner->wm);
    i32 popup_x = surface_screen.x0 + item_rect.x0;
    i32 popup_y = surface_screen.y0 + menu_bar_height(owner);
    return menu_session_open_level(gui_process, owner, owner_serial, item->submenu, popup_x,
                                   popup_y, 0u, (u32)bar_index);
}

static void menu_session_init(MenuPopupSession *session, u64 owner_hwnd, u64 bar_menu, u32 flags,
                              int bar_focus_only)
{
    memset(session, 0, sizeof *session);
    session->active = 1;
    session->bar_focus_only = bar_focus_only;
    session->bar_active_index = -1;
    session->pending_bar_index = -1;
    session->pending_open_level = -1;
    session->pending_open_item = -1;
    session->pending_close_above = -1;
    session->flags = flags;
    session->owner_hwnd = owner_hwnd;
    session->bar_menu = bar_menu;
}

static int menu_session_notify_enter(Win *owner, u32 owner_serial, u64 bar_menu, u32 flags)
{
    if (flags & TPM_NONOTIFY) {
        return 1;
    }

    int is_popup_track = (bar_menu == 0u);
    win_call_proc(owner, WM_ENTERMENULOOP, (u64)is_popup_track, 0u, 1);

    if (!menu_owner_is_alive(owner, owner_serial)) {
        return 0;
    }

    if (bar_menu != 0u) {
        win_call_proc(owner, WM_INITMENU, bar_menu, 0u, 1);

        if (!menu_owner_is_alive(owner, owner_serial)) {
            return 0;
        }
    }

    return 1;
}

static void menu_session_process_pending(GuiProc *gui_process, MenuPopupSession *session,
                                         Win *owner, u32 owner_serial)
{
    if (session->pending_close_above >= 0) {
        int keep = session->pending_close_above;
        session->pending_close_above = -1;
        menu_session_close_above(session, keep);
    }

    if (session->pending_bar_index >= 0) {
        int next_bar = session->pending_bar_index;
        int activate_leaf = session->pending_bar_activate;
        session->pending_bar_index = -1;
        session->pending_bar_activate = 0;

        if (!menu_session_open_bar_index(gui_process, owner, owner_serial, next_bar,
                                         activate_leaf) &&
            !session->done) {
            session->cancelled = 1;
            session->done = 1;
            return;
        }
    }

    if (session->pending_open_level >= 0) {
        int parent_level = session->pending_open_level;
        int item_index = session->pending_open_item;
        session->pending_open_level = -1;
        session->pending_open_item = -1;

        if (parent_level < session->depth) {
            menu_session_close_above(session, parent_level);
            MenuPopupLevel *parent = &session->levels[parent_level];
            MenuObject *parent_menu = menu_get(gui_process, parent->hmenu);

            if (parent_menu && item_index >= 0 && (u32)item_index < parent_menu->count &&
                parent_menu->items[item_index].submenu != 0u) {
                i32 submenu_x = parent->x + parent->width - MENU_POPUP_PAD_X;
                i32 submenu_y = parent->y + menu_popup_item_top(parent_menu, (u32)item_index);
                menu_session_open_level(gui_process, owner, owner_serial,
                                        parent_menu->items[item_index].submenu, submenu_x,
                                        submenu_y, 0u, (u32)item_index);
            }
        }
    }
}

static u64 menu_session_finish(GuiProc *gui_process, MenuPopupSession *session, Win *owner,
                               u32 owner_serial, u64 owner_hwnd, u64 bar_menu, u32 flags)
{
    u32 chosen_command = session->cancelled ? 0u : session->selected_command;
    int was_cancelled = session->cancelled;
    int was_opened = session->opened;
    int is_popup_track = (bar_menu == 0u);
    Window *focused = wm_focused();
    int restore_owner_focus = (focused && menu_session_find_level(session, focused) >= 0) ||
                              (owner->wm && focused == owner->wm);
    menu_session_close_above(session, -1);
    session->active = 0;
    session->bar_active_index = -1;

    if (menu_owner_is_alive(owner, owner_serial)) {
        win_paint_menu_bar(owner);

        if (restore_owner_focus && owner->wm && owner->wm->visible) {
            wm_focus(owner->wm);
        }

        if (!(flags & TPM_NONOTIFY)) {
            win_call_proc(owner, WM_EXITMENULOOP, (u64)is_popup_track, 0u, 1);
        }

        if (!was_cancelled && chosen_command != 0u && !(flags & TPM_RETURNCMD) &&
            menu_owner_is_alive(owner, owner_serial)) {
            post_tid(gui_process, owner->tid, owner_hwnd, WM_COMMAND, (u64)chosen_command, 0u, 0,
                     Q_BACK);
        }
    }

    if (!was_opened) {
        if (!(flags & TPM_RETURNCMD) && menu_owner_is_alive(owner, owner_serial)) {
            w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        }

        return 0u;
    }

    if (flags & TPM_RETURNCMD) {
        return was_cancelled ? 0u : (u64)chosen_command;
    }

    return 1u;
}

static u64 menu_run_popup_session(GuiProc *gui_process, Win *owner, u64 initial_menu, u64 bar_menu,
                                  int bar_index, int bar_focus_only, i32 anchor_x, i32 anchor_y,
                                  u32 flags)
{
    if (!g_gui || !gui_process || !owner || !owner->used) {
        return 0u;
    }

    MenuPopupSession *session = &gui_process->menu_session;

    if (session->active) {
        return 0u;
    }

    u32 owner_serial = owner->serial;
    u64 owner_hwnd = hwnd_of(owner);
    menu_session_init(session, owner_hwnd, bar_menu, flags, bar_focus_only);

    if (!menu_session_notify_enter(owner, owner_serial, bar_menu, flags)) {
        session->active = 0;
        return 0u;
    }

    int opened = 0;

    if (bar_menu != 0u) {
        opened = menu_session_open_bar_index(gui_process, owner, owner_serial, bar_index,
                                             !bar_focus_only);
    } else {
        opened = menu_session_open_level(gui_process, owner, owner_serial, initial_menu, anchor_x,
                                         anchor_y, flags, 0u);
    }

    if (!opened && !session->done) {
        session->cancelled = 1;
        session->done = 1;
    }

    while (!session->done) {
        menu_session_process_pending(gui_process, session, owner, owner_serial);

        if (session->done) {
            break;
        }

        sched_block(session, 0);

        if (!menu_owner_is_alive(owner, owner_serial)) {
            session->cancelled = 1;
            session->done = 1;
        }
    }

    return menu_session_finish(gui_process, session, owner, owner_serial, owner_hwnd, bar_menu,
                               flags);
}

/* ------------------------------------------- Window manager hooks */

static int menu_session_owns_window(const GuiProc *gui_process, const Win *window)
{
    return gui_process && window && gui_process->menu_session.active &&
           gui_process->menu_session.owner_hwnd == hwnd_of(window);
}

int menu_route_owner_mouse(GuiProc *gui_process, Win *window, const WmEvent *event)
{
    if (!menu_session_owns_window(gui_process, window) || !window->wm) {
        return 0;
    }

    MenuPopupSession *session = &gui_process->menu_session;
    Rect surface_rect = wm_client_rect(window->wm);
    i32 screen_x = surface_rect.x0 + event->x;
    i32 screen_y = surface_rect.y0 + event->y;

    for (int i = session->depth - 1; i >= 0; i--) {
        MenuPopupLevel *level = &session->levels[i];

        if (!level->wm_window) {
            continue;
        }

        if (screen_x >= level->x && screen_x < level->x + level->width && screen_y >= level->y &&
            screen_y < level->y + level->height) {
            WmEvent popup_event = *event;
            popup_event.x = screen_x - level->x;
            popup_event.y = screen_y - level->y;
            menu_popup_event(level->wm_window, &popup_event);
            return 1;
        }
    }

    i32 bar_height = menu_bar_height(window);

    if (bar_height > 0 && event->y >= 0 && event->y < bar_height) {
        return 0;
    }

    if (event->type == WE_MOUSE_DOWN || (event->type == WE_MOUSE_UP && session->bar_menu != 0u)) {
        menu_session_cancel(session);
    }

    return 1;
}

int menu_route_owner_key(GuiProc *gui_process, Win *window, const WmEvent *event)
{
    if (!menu_session_owns_window(gui_process, window) || gui_process->menu_session.depth != 0) {
        return 0;
    }

    MenuPopupSession *session = &gui_process->menu_session;

    if (!event->down) {
        return 1;
    }

    if (event->vk == VK_ESCAPE ||
        ((event->vk == VK_F10 || event->vk == VK_MENU) && !event->repeat)) {
        menu_session_cancel(session);
        return 1;
    }

    if (event->vk == VK_LEFT) {
        menu_session_step_bar(gui_process, session, -1);
        return 1;
    }

    if (event->vk == VK_RIGHT) {
        menu_session_step_bar(gui_process, session, 1);
        return 1;
    }

    if ((event->vk == VK_DOWN || event->vk == VK_RETURN) && session->bar_active_index >= 0) {
        session->bar_focus_only = 0;
        menu_session_request_bar_item(session, session->bar_active_index, event->vk == VK_RETURN);
        return 1;
    }

    if (event->ch != 0u && session->bar_menu != 0u) {
        MenuObject *bar = menu_get(gui_process, session->bar_menu);
        int match = bar ? menu_find_mnemonic(bar, (char)event->ch) : -1;

        if (match >= 0) {
            session->bar_focus_only = 0;
            menu_session_request_bar_item(session, match, 1);
        }
    }

    return 1;
}

void menu_on_owner_focus_lost(GuiProc *gui_process, Win *window)
{
    if (!menu_session_owns_window(gui_process, window)) {
        return;
    }

    MenuPopupSession *session = &gui_process->menu_session;

    if (session->depth == 0 && !session->suppress_focus_close) {
        menu_session_cancel(session);
    }
}

int win_menu_bar_mouse_event(GuiProc *gui_process, Win *window, const WmEvent *event)
{
    i32 bar_height = menu_bar_height(window);

    if (bar_height <= 0 || !window->wm || event->y < 0 || event->y >= bar_height) {
        if (window->menu_bar_hover >= 0) {
            window->menu_bar_hover = -1;
            win_paint_menu_bar(window);
        }

        return 0;
    }

    i32 hit = menu_bar_hit_test(gui_process, window, event->x, event->y);
    MenuPopupSession *session = gui_process ? &gui_process->menu_session : NULL;
    int session_on_bar =
        menu_session_owns_window(gui_process, window) && session->bar_menu == window->menu;

    if (event->type == WE_MOUSE_MOVE) {
        if (hit != window->menu_bar_hover) {
            window->menu_bar_hover = hit;
            win_paint_menu_bar(window);
        }

        if (session_on_bar && hit >= 0 && hit != session->bar_active_index) {
            menu_session_request_bar_item(session, hit, 0);
        }

        return 1;
    }

    if (event->type == WE_MOUSE_UP && event->button == MOUSE_BUTTON_LEFT) {
        if (session_on_bar && hit >= 0 && session->depth == 0 && hit == session->bar_active_index) {
            MenuObject *bar = menu_get(gui_process, session->bar_menu);

            if (bar && (u32)hit < bar->count && bar->items[hit].submenu == 0u &&
                !menu_item_is_disabled(&bar->items[hit])) {
                menu_session_request_bar_item(session, hit, 1);
            }
        }

        return 1;
    }

    if (event->type == WE_MOUSE_DOWN && event->button == MOUSE_BUTTON_LEFT && hit >= 0) {
        if (session_on_bar) {
            if (hit == session->bar_active_index && session->depth > 0) {
                menu_session_cancel(session);
            } else {
                session->bar_focus_only = 0;
                menu_session_request_bar_item(session, hit, 1);
            }

            return 1;
        }

        Rect surface_rect = wm_client_rect(window->wm);
        i32 screen_x = surface_rect.x0 + event->x;
        i32 screen_y = surface_rect.y0 + event->y;
        post_ex(gui_process, hwnd_of(window), WM_NCLBUTTONDOWN, HTMENU, make_lp(screen_x, screen_y),
                0, Q_BACK | Q_HW | (event->injected ? 0 : Q_LOCAL));
        return 1;
    }

    return 1;
}

void win_menu_bar_mouse_leave(Win *window)
{
    if (!window || window->menu_bar_hover < 0) {
        return;
    }

    window->menu_bar_hover = -1;
    win_paint_menu_bar(window);
}

void menu_on_bar_click(Win *window, i32 screen_x, i32 screen_y)
{
    if (!window || !window->used || !window->wm || window->menu == 0u) {
        return;
    }

    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return;
    }

    Rect surface_rect = wm_client_rect(window->wm);
    i32 local_x = screen_x - surface_rect.x0;
    i32 local_y = screen_y - surface_rect.y0;
    i32 hit = menu_bar_hit_test(gui_process, window, local_x, local_y);

    if (hit < 0) {
        return;
    }

    menu_run_popup_session(gui_process, window, 0u, window->menu, hit, 0, screen_x, screen_y, 0u);
}

void menu_on_syskey(Win *window, u32 key_char)
{
    if (!window || !window->used || !window->wm || window->menu == 0u) {
        return;
    }

    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return;
    }

    MenuObject *bar = menu_get(gui_process, window->menu);

    if (!bar || bar->count == 0u) {
        return;
    }

    int bar_focus_only = (key_char == 0u);
    int target_index = bar_focus_only ? 0 : menu_find_mnemonic(bar, (char)key_char);

    if (target_index < 0) {
        return;
    }

    menu_run_popup_session(gui_process, window, 0u, window->menu, target_index, bar_focus_only, 0,
                           0, 0u);
}

void menu_on_win_destroy(Win *window)
{
    if (!window || !window->owner || !window->owner->gui_state) {
        return;
    }

    GuiProc *gui_process = window->owner->gui_state;
    MenuPopupSession *session = &gui_process->menu_session;

    if (session->active && session->owner_hwnd == hwnd_of(window)) {
        session->cancelled = 1;
        session->done = 1;
        menu_session_close_above(session, -1);
        sched_wake(session);
    }

    if (window->menu != 0u) {
        u64 menu_handle = window->menu;
        window->menu = 0u;
        menu_destroy_recursive(gui_process, menu_handle, 0);
    }

    if (window->system_menu != 0u) {
        u64 system_menu_handle = window->system_menu;
        window->system_menu = 0u;
        menu_destroy_recursive(gui_process, system_menu_handle, 0);
    }
}

void menu_cleanup(GuiProc *gui_process)
{
    if (!gui_process) {
        return;
    }

    if (gui_process->menu_session.active) {
        menu_session_close_above(&gui_process->menu_session, -1);
        gui_process->menu_session.active = 0;
    }

    for (u32 i = 0; i < MAX_MENUS; i++) {
        if (gui_process->menus[i].items || gui_process->menus[i].text_pool) {
            menu_free_items(&gui_process->menus[i]);
        }

        gui_process->menus[i].used = 0;
    }
}

u64 menu_get_bar_info_kernel(u64 hwnd, u32 object_id, u32 item_index, WinMenuBarInfo *info_io)
{
    Win *window = win_live(hwnd);
    GuiProc *gui_process = gp_get();

    if (!window || !gui_process) {
        return 0u;
    }

    if (info_io->cb_size < (u32)sizeof(WinMenuBarInfo)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (object_id != OBJID_MENU) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i32 bar_height = menu_bar_height(window);

    if (bar_height <= 0 || !window->wm || window->menu == 0u) {
        return 0u;
    }

    Rect surface_rect = wm_client_rect(window->wm);
    Rect target_rect;

    if (item_index == 0u) {
        target_rect =
            rect(surface_rect.x0, surface_rect.y0, surface_rect.x1, surface_rect.y0 + bar_height);
    } else {
        Rect local_item;

        if (!menu_bar_item_rect(gui_process, window, item_index - 1u, &local_item)) {
            return fail(ERROR_MENU_ITEM_NOT_FOUND);
        }

        target_rect = rect_move(local_item, surface_rect.x0, surface_rect.y0);
    }

    info_io->left = target_rect.x0;
    info_io->top = target_rect.y0;
    info_io->right = target_rect.x1;
    info_io->bottom = target_rect.y1;
    info_io->hmenu = window->menu;
    info_io->hwnd_menu = 0u;
    info_io->flags = 0u;

    if (gui_process->menu_session.active && gui_process->menu_session.owner_hwnd == hwnd) {
        info_io->flags |= MENU_BAR_FLAG_FOCUSED;

        if (item_index > 0u &&
            (int)(item_index - 1u) == gui_process->menu_session.bar_active_index) {
            info_io->flags |= MENU_BAR_FLAG_ITEM_FOCUSED;
        }
    }

    return 1u;
}

u64 GetMenu(u64 *a)
{
    Win *window = win_live(a[0]);

    if (!window || window->is_child) {
        return 0u;
    }

    return window->menu;
}

static void menu_notify_layout_change(Win *window, int allow_sync)
{
    Rect client_rect = win_client(window);
    invalidate(window, client_rect, 1);
    u64 size_type = (window->wm && window->wm->maximized) ? SIZE_MAXIMIZED : SIZE_RESTORED;
    u64 size_lparam = make_lp(client_rect.x1, client_rect.y1);

    if (allow_sync && window->owner == g_proc && window->tid == g_thread->tid) {
        win_call_proc(window, WM_SIZE, size_type, size_lparam, 1);
    } else if (window->owner && window->owner->gui_state) {
        post_tid(window->owner->gui_state, window->tid, hwnd_of(window), WM_SIZE, size_type,
                 size_lparam, 0, Q_BACK);
    }
}

void menu_on_window_detached(Win *window)
{
    if (!window || !window->used) {
        return;
    }

    i32 old_height = menu_bar_height(window);
    window->menu = 0u;
    window->menu_bar_hover = -1;
    window->menu_bar_dirty = 0;

    if (old_height > 0 && window->owner && !window->owner->exiting && !window->owner->killed) {
        menu_notify_layout_change(window, 0);
    }
}

u64 SetMenu(u64 *a)
{
    Win *window = win_live(a[0]);
    GuiProc *gui_process = gp_get();

    if (!window || !gui_process || window->is_child) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    u64 new_menu = a[1];

    if (new_menu != 0u && !menu_get(gui_process, new_menu)) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    i32 old_height = menu_bar_height(window);
    window->menu = new_menu;
    window->menu_bar_hover = -1;
    i32 new_height = menu_bar_height(window);

    if (new_height > 0) {
        window->menu_bar_dirty = 1;
        win_paint_menu_bar(window);
    } else {
        window->menu_bar_dirty = 0;
    }

    if (new_height != old_height) {
        menu_notify_layout_change(window, 1);
    }

    return 1u;
}

u64 DrawMenuBar(u64 *a)
{
    Win *window = win_live(a[0]);

    if (!window) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    win_paint_menu_bar(window);
    return 1u;
}

u64 HiliteMenuItem(u64 *a)
{
    Win *window = win_live(a[0]);
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[1]);

    if (!window || !menu) {
        return 0u;
    }

    u32 flags = (u32)a[3];
    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, (u32)a[2], (flags & MF_BYPOSITION) != 0u, &owner_menu,
                        &item_index)) {
        return 0u;
    }

    if (flags & MF_HILITE) {
        owner_menu->items[item_index].state |= MFS_HILITE;
    } else {
        owner_menu->items[item_index].state &= ~MFS_HILITE;
    }

    win_paint_menu_bar(window);
    return 1u;
}

u64 GetMenuBarInfo(u64 *a)
{
    if (!uok(a[3], sizeof(WinMenuBarInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    WinMenuBarInfo info;
    memcpy(&info, (const void *)a[3], sizeof info);

    if (!menu_get_bar_info_kernel(a[0], (u32)a[1], (u32)a[2], &info)) {
        return 0u;
    }

    memcpy((void *)a[3], &info, sizeof info);
    return 1u;
}

u64 TrackPopupMenuEx(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);
    Win *owner = win_live(a[4]);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    if (!owner) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    if (a[5] != 0u) {
        if (!uok(a[5], sizeof(WinTpmParams), 0)) {
            return fail(ERROR_NOACCESS);
        }

        WinTpmParams params;
        memcpy(&params, (const void *)a[5], sizeof params);

        if (params.cb_size < (u32)sizeof(WinTpmParams)) {
            return fail(ERROR_INVALID_PARAMETER);
        }
    }

    return menu_run_popup_session(gui_process, owner, a[0], 0u, -1, 0, (i32)a[2], (i32)a[3],
                                  (u32)a[1]);
}

u64 TrackPopupMenu(u64 *a)
{
    u64 ex_args[] = {a[0], a[1], a[2], a[3], a[5], 0u};
    return TrackPopupMenuEx(ex_args);
}

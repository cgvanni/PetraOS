/* user32_menu.c -- user32.dll: Win32 menu objects, PE RT_MENU/MENUEX resource loading,
 * and menu item query/mutation APIs.
 *
 * Known gaps:
 *   - Owner-drawn menus (MFT_OWNERDRAW / WM_MEASUREITEM / WM_DRAWITEM) are not implemented;
 *     MFT_OWNERDRAW items are stored and returned by query APIs, and draw using their string
 *     caption if present or a blank row otherwise.
 *   - Multi-row wrapped menu bars and multi-column popups (MFT_MENUBREAK / MFT_MENUBARBREAK)
 *     are not implemented; menu bars stay single-row and popups stay single-column.
 *   - Custom item bitmaps (hbmpItem / hbmpChecked / hbmpUnchecked) are stored and returned by
 *     GetMenuItemInfo / SetMenuItemBitmaps, but are not rendered inside menu rows.
 *   - TrackPopupMenuEx validates TPMPARAMS.cbSize, but ignores rcExclude and TPM_VERTICAL
 *     during popup placement.
 *   - MENUINFO fields cyMax, hbrBack, and MNS_NOTIFYBYPOS are stored and returned by
 *     GetMenuInfo, but are not yet applied to popup layout, background brushes, or command
 *     dispatch.
 *   - WM_MENUSELECT notifications (status-bar help text) are not sent.
 *   - The modal popup tracking loop blocks on menu events and does not dispatch unrelated
 *     window messages (such as WM_TIMER or background WM_PAINT) while a popup is open.
 *   - Popups taller than the screen do not scroll.
 *   - Dialog-template menu references are currently discarded by user32_dialog.c.
 *   - GetMenuBarInfo supports OBJID_MENU only (not OBJID_SYSMENU or OBJID_CLIENT).
 *   - Individual menu captions are limited to MENU_ITEM_TEXT_LIMIT (512) UTF-16 code units,
 *     and each menu's caption pool is capped at MENU_TEXT_POOL_MAX_PAGES (64 KB); longer
 *     captions fail with ERROR_INVALID_PARAMETER and full pools fail with ERROR_NOT_ENOUGH_MEMORY.
 *   - LoadMenuIndirectA/W, GetMenuItemRect, MenuItemFromPoint, SetMenuContextHelpId,
 *     IsMenu, GetMenuDefaultItem, and EndMenu are not implemented.
 */
#include "gui32_int.h"

typedef char
    check_menu_handle_range[(H_MENU0 + GUI_HANDLE_STEP * MAX_MENUS <= H_MENU_END) ? 1 : -1];

enum {
    MENU_MAX_DEPTH = 16,
    MENU_MAX_ITEMS = 1024,
    MENU_POPUP_CHECK_SIZE = 13,
    MENU_LEGACY_TYPE_MASK = MFT_BITMAP | MFT_MENUBARBREAK | MFT_MENUBREAK | MFT_OWNERDRAW |
                            MFT_RADIOCHECK | MFT_SEPARATOR | MFT_RIGHTORDER | MFT_RIGHTJUSTIFY,
    MENU_LEGACY_STATE_MASK = MFS_GRAYED | MFS_CHECKED | MFS_HILITE | MFS_DEFAULT,
    MENU_CHECK_MARK_SHIFT = 16,
    MENU_STATE_POPUP_COUNT_SHIFT = 8,
    MENU_STATE_LOW_MASK = 0xFFu,
    MENU_TEMPLATE_VERSION_STANDARD = 0,
    MENU_TEMPLATE_VERSION_EX = 1,
    MENU_EX_ALIGN_BYTES = 4,
    MENU_SYSTEM_LABEL_CAPACITY = 32,
};

static TableFullLogState s_menu_table_full_log;

static u64 menu_handle_of(const GuiProc *gui_process, const MenuObject *menu)
{
    return H_MENU0 + GUI_HANDLE_STEP * (u64)(menu - gui_process->menus);
}

MenuObject *menu_get(GuiProc *gui_process, u64 handle)
{
    u32 slot = 0u;

    if (!gui_process || !gui_handle_slot(handle, H_MENU0, MAX_MENUS, &slot)) {
        return NULL;
    }

    if (!gui_process->menus[slot].used) {
        return NULL;
    }

    return &gui_process->menus[slot];
}

static MenuObject *menu_alloc(GuiProc *gui_process, u64 *handle_out)
{
    for (u32 i = 0; i < MAX_MENUS; i++) {
        MenuObject *menu = &gui_process->menus[i];

        if (menu->used) {
            continue;
        }

        memset(menu, 0, sizeof *menu);
        menu->used = 1;
        *handle_out = menu_handle_of(gui_process, menu);
        return menu;
    }

    log_table_full("menu", MAX_MENUS, &s_menu_table_full_log);
    w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
}

const u16 *menu_item_text(const MenuObject *menu, const MenuItemObject *item)
{
    static const u16 k_empty_text = 0u;

    if (!menu || !item || item->text_length == 0u || !menu->text_pool) {
        return &k_empty_text;
    }

    return menu->text_pool + item->text_offset;
}

void menu_free_items(MenuObject *menu)
{
    if (menu->items && menu->page_count > 0u) {
        pages_free(menu->items, menu->page_count);
    }

    if (menu->text_pool && menu->text_pages > 0u) {
        pages_free(menu->text_pool, menu->text_pages);
    }

    menu->items = NULL;
    menu->count = 0u;
    menu->capacity = 0u;
    menu->page_count = 0u;
    menu->text_pool = NULL;
    menu->text_used = 0u;
    menu->text_capacity = 0u;
    menu->text_pages = 0u;
}

static u32 menu_text_live_units(const MenuObject *menu)
{
    u32 live_units = 0u;

    for (u32 i = 0; i < menu->count; i++) {
        if (menu->items[i].text_length > 0u) {
            live_units += menu->items[i].text_length + 1u;
        }
    }

    return live_units;
}

static u32 menu_text_pool_page_count(const MenuObject *menu, u32 live_units, u32 extra_units)
{
    u32 needed_bytes = (live_units + extra_units) * (u32)sizeof(u16);
    u32 minimal_pages = (needed_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;

    if (minimal_pages > MENU_TEXT_POOL_MAX_PAGES) {
        return 0u;
    }

    u32 new_pages = minimal_pages;

    if (live_units > menu->text_capacity / 2u && new_pages < menu->text_pages * 2u) {
        new_pages = menu->text_pages * 2u;
    }

    if (new_pages > MENU_TEXT_POOL_MAX_PAGES) {
        new_pages = MENU_TEXT_POOL_MAX_PAGES;
    }

    return new_pages;
}

static u32 menu_text_pool_move(MenuObject *menu, u16 *new_pool)
{
    u32 write_offset = 0u;

    for (u32 i = 0; i < menu->count; i++) {
        u32 length = menu->items[i].text_length;

        if (length == 0u || !menu->text_pool) {
            menu->items[i].text_offset = 0u;
            continue;
        }

        memcpy(new_pool + write_offset, menu->text_pool + menu->items[i].text_offset,
               (usize)(length + 1u) * sizeof(u16));
        menu->items[i].text_offset = write_offset;
        write_offset += length + 1u;
    }

    return write_offset;
}

static int menu_reserve_text_pool(MenuObject *menu, u32 extra_units)
{
    if (extra_units <= menu->text_capacity - menu->text_used) {
        return 1;
    }

    u32 live_units = menu_text_live_units(menu);
    u32 new_pages = menu_text_pool_page_count(menu, live_units, extra_units);

    if (new_pages == 0u) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    u16 *new_pool = pages_alloc(new_pages, 1);

    if (!new_pool) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    u32 write_offset = menu_text_pool_move(menu, new_pool);

    if (menu->text_pool && menu->text_pages > 0u) {
        pages_free(menu->text_pool, menu->text_pages);
    }

    menu->text_pool = new_pool;
    menu->text_used = write_offset;
    menu->text_capacity = (new_pages * PAGE_SIZE) / (u32)sizeof(u16);
    menu->text_pages = new_pages;
    return 1;
}

static int menu_store_text_units(MenuObject *menu, const u16 *src, u32 length, u32 *offset_out,
                                 u32 *length_out)
{
    if (length == 0u) {
        *offset_out = 0u;
        *length_out = 0u;
        return 1;
    }

    if (length > MENU_ITEM_TEXT_LIMIT) {
        w32_set_err(ERROR_INVALID_PARAMETER);
        return 0;
    }

    if (!menu_reserve_text_pool(menu, length + 1u)) {
        return 0;
    }

    u32 offset = menu->text_used;
    memcpy(menu->text_pool + offset, src, (usize)length * sizeof(u16));
    menu->text_pool[offset + length] = 0u;
    menu->text_used += length + 1u;
    *offset_out = offset;
    *length_out = length;
    return 1;
}

static int menu_store_user_text(MenuObject *menu, u64 user_ptr, int wide, u32 *offset_out,
                                u32 *length_out)
{
    if (user_ptr == 0u) {
        *offset_out = 0u;
        *length_out = 0u;
        return 1;
    }

    u16 local_text[MENU_ITEM_TEXT_LIMIT];
    u64 step = wide ? sizeof(u16) : sizeof(u8);
    u32 length = 0u;

    while (1) {
        if (!uok(user_ptr + (u64)length * step, step, 0)) {
            w32_set_err(ERROR_NOACCESS);
            return 0;
        }

        u16 code_unit = wide ? *(const u16 *)(user_ptr + (u64)length * step)
                             : (u16)(*(const u8 *)(user_ptr + (u64)length));

        if (code_unit == 0u) {
            break;
        }

        if (length >= MENU_ITEM_TEXT_LIMIT) {
            w32_set_err(ERROR_INVALID_PARAMETER);
            return 0;
        }

        local_text[length++] = code_unit;
    }

    return menu_store_text_units(menu, local_text, length, offset_out, length_out);
}

static int menu_visit_mark(GuiProc *gui_process, const MenuObject *menu,
                           u64 visited[MENU_VISIT_WORDS])
{
    u32 slot = (u32)(menu - gui_process->menus);
    u32 word = slot / MENU_VISIT_WORD_BITS;
    u64 bit = 1ull << (slot % MENU_VISIT_WORD_BITS);

    if (visited[word] & bit) {
        return 0;
    }

    visited[word] |= bit;
    return 1;
}

static int menu_reserve_items(MenuObject *menu, u32 needed)
{
    if (needed <= menu->capacity) {
        return 1;
    }

    if (needed > MENU_MAX_ITEMS) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    u32 needed_bytes = needed * (u32)sizeof(MenuItemObject);
    u32 new_pages = (needed_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;

    if (new_pages < menu->page_count * 2u) {
        new_pages = menu->page_count * 2u;
    }

    MenuItemObject *new_items = pages_alloc(new_pages, 1);

    if (!new_items) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    u32 new_capacity = (new_pages * PAGE_SIZE) / (u32)sizeof(MenuItemObject);

    if (menu->items && menu->count > 0u) {
        memcpy(new_items, menu->items, (usize)menu->count * sizeof(MenuItemObject));
    }

    if (menu->items && menu->page_count > 0u) {
        pages_free(menu->items, menu->page_count);
    }

    menu->items = new_items;
    menu->capacity = new_capacity;
    menu->page_count = new_pages;
    return 1;
}

static int menu_contains_handle_visited(GuiProc *gui_process, u64 root_handle, u64 target_handle,
                                        int depth, u64 visited[MENU_VISIT_WORDS])
{
    if (root_handle == 0u || target_handle == 0u || depth >= MENU_MAX_DEPTH) {
        return 0;
    }

    if (root_handle == target_handle) {
        return 1;
    }

    MenuObject *menu = menu_get(gui_process, root_handle);

    if (!menu || !menu_visit_mark(gui_process, menu, visited)) {
        return 0;
    }

    for (u32 i = 0; i < menu->count; i++) {
        if (menu->items[i].submenu &&
            menu_contains_handle_visited(gui_process, menu->items[i].submenu, target_handle,
                                         depth + 1, visited)) {
            return 1;
        }
    }

    return 0;
}

static int menu_contains_handle(GuiProc *gui_process, u64 root_handle, u64 target_handle)
{
    u64 visited[MENU_VISIT_WORDS];
    memset(visited, 0, sizeof visited);
    return menu_contains_handle_visited(gui_process, root_handle, target_handle, 0, visited);
}

static void menu_detach_from_windows(GuiProc *gui_process, u64 menu_handle)
{
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        Win *window = &g_wins[i];

        if (!window->used || window->owner != gui_process->owner) {
            continue;
        }

        if (window->menu == menu_handle) {
            menu_on_window_detached(window);
        }

        if (window->system_menu == menu_handle) {
            window->system_menu = 0u;
        }
    }
}

int menu_destroy_recursive(GuiProc *gui_process, u64 menu_handle, int depth)
{
    if (depth >= MENU_MAX_DEPTH) {
        return 0;
    }

    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return 0;
    }

    menu->used = 0;
    menu_detach_from_windows(gui_process, menu_handle);

    for (u32 i = 0; i < menu->count; i++) {
        u64 submenu_handle = menu->items[i].submenu;

        if (submenu_handle) {
            menu_destroy_recursive(gui_process, submenu_handle, depth + 1);
        }
    }

    menu_free_items(menu);
    return 1;
}

static int menu_write_user_text(const u16 *src, u32 src_len, u64 user_ptr, u32 capacity, int wide,
                                u32 *written_out)
{
    if (user_ptr == 0u || capacity == 0u) {
        *written_out = src_len;
        return 1;
    }

    u32 copy_len = src_len;

    if (copy_len >= capacity) {
        copy_len = capacity - 1u;
    }

    u64 bytes_needed = (u64)(copy_len + 1u) * (wide ? sizeof(u16) : 1u);

    if (!uok(user_ptr, bytes_needed, 1)) {
        return 0;
    }

    if (wide) {
        u16 *dest = (u16 *)user_ptr;

        for (u32 i = 0; i < copy_len; i++) {
            dest[i] = src[i];
        }

        dest[copy_len] = 0u;
    } else {
        char *dest = (char *)user_ptr;

        for (u32 i = 0; i < copy_len; i++) {
            dest[i] = (src[i] < WIN_ASCII_LIMIT) ? (char)src[i] : '?';
        }

        dest[copy_len] = '\0';
    }

    *written_out = copy_len;
    return 1;
}

static int menu_find_by_command_visited(GuiProc *gui_process, MenuObject *menu, u32 command_id,
                                        int depth, u64 visited[MENU_VISIT_WORDS],
                                        MenuObject **owner_out, u32 *index_out)
{
    if (!menu || depth >= MENU_MAX_DEPTH || !menu_visit_mark(gui_process, menu, visited)) {
        return 0;
    }

    for (u32 i = 0; i < menu->count; i++) {
        if (menu->items[i].id == command_id) {
            *owner_out = menu;
            *index_out = i;
            return 1;
        }
    }

    for (u32 i = 0; i < menu->count; i++) {
        if (!menu->items[i].submenu) {
            continue;
        }

        MenuObject *submenu = menu_get(gui_process, menu->items[i].submenu);

        if (menu_find_by_command_visited(gui_process, submenu, command_id, depth + 1, visited,
                                         owner_out, index_out)) {
            return 1;
        }
    }

    return 0;
}

static int menu_find_by_command(GuiProc *gui_process, MenuObject *menu, u32 command_id,
                                MenuObject **owner_out, u32 *index_out)
{
    u64 visited[MENU_VISIT_WORDS];
    memset(visited, 0, sizeof visited);
    return menu_find_by_command_visited(gui_process, menu, command_id, 0, visited, owner_out,
                                        index_out);
}

int menu_find_item(GuiProc *gui_process, MenuObject *menu, u32 item_key, int by_position,
                   MenuObject **owner_out, u32 *index_out)
{
    if (!menu) {
        return 0;
    }

    if (by_position) {
        if (item_key >= menu->count) {
            return 0;
        }

        *owner_out = menu;
        *index_out = item_key;
        return 1;
    }

    return menu_find_by_command(gui_process, menu, item_key, owner_out, index_out);
}

int menu_item_is_separator(const MenuItemObject *item)
{
    return (item->type & MFT_SEPARATOR) != 0u;
}

int menu_item_is_disabled(const MenuItemObject *item) { return (item->state & MFS_GRAYED) != 0u; }

void menu_format_label(const u16 *src, char *label_out, usize label_capacity, char *shortcut_out,
                       usize shortcut_capacity, char *mnemonic_out)
{
    usize label_pos = 0u;
    usize shortcut_pos = 0u;
    int in_shortcut = 0;
    char mnemonic = '\0';

    for (u32 i = 0; i < MENU_ITEM_TEXT_LIMIT && src[i] != 0u; i++) {
        u16 code_unit = src[i];
        char ascii_char = (code_unit < WIN_ASCII_LIMIT) ? (char)code_unit : '?';

        if (!in_shortcut && (ascii_char == '\t' || ascii_char == '\b')) {
            in_shortcut = 1;
            continue;
        }

        if (!in_shortcut && ascii_char == '&') {
            if (i + 1u < MENU_ITEM_TEXT_LIMIT && src[i + 1u] == '&') {
                if (label_pos + 1u < label_capacity) {
                    label_out[label_pos++] = '&';
                }

                i++;
            } else if (i + 1u < MENU_ITEM_TEXT_LIMIT && src[i + 1u] != 0u) {
                if (mnemonic == '\0' && src[i + 1u] < WIN_ASCII_LIMIT) {
                    mnemonic = (char)src[i + 1u];
                }
            }

            continue;
        }

        if (in_shortcut) {
            if (shortcut_out && shortcut_pos + 1u < shortcut_capacity) {
                shortcut_out[shortcut_pos++] = ascii_char;
            }
        } else {
            if (label_pos + 1u < label_capacity) {
                label_out[label_pos++] = ascii_char;
            }
        }
    }

    if (label_capacity > 0u) {
        label_out[label_pos] = '\0';
    }

    if (shortcut_out && shortcut_capacity > 0u) {
        shortcut_out[shortcut_pos] = '\0';
    }

    if (mnemonic_out) {
        *mnemonic_out = mnemonic;
    }
}

static u32 menu_state_from_flags(u32 flags)
{
    u32 state = 0u;

    if ((flags & (MF_GRAYED | MF_DISABLED)) != 0u) {
        state |= MFS_GRAYED;
    }

    if (flags & MF_CHECKED) {
        state |= MFS_CHECKED;
    }

    if (flags & MF_HILITE) {
        state |= MFS_HILITE;
    }

    return state;
}

static int menu_insert_slot(MenuObject *menu, u32 position, MenuItemObject **slot_out)
{
    if (!menu_reserve_items(menu, menu->count + 1u)) {
        return 0;
    }

    if (position > menu->count) {
        position = menu->count;
    }

    for (u32 i = menu->count; i > position; i--) {
        menu->items[i] = menu->items[i - 1u];
    }

    memset(&menu->items[position], 0, sizeof(MenuItemObject));
    menu->count++;
    *slot_out = &menu->items[position];
    return 1;
}

static void menu_remove_slot(MenuObject *menu, u32 position)
{
    if (position >= menu->count) {
        return;
    }

    for (u32 i = position; i + 1u < menu->count; i++) {
        menu->items[i] = menu->items[i + 1u];
    }

    menu->count--;
}

static int menu_apply_legacy_fields(GuiProc *gui_process, MenuObject *menu, MenuItemObject *item,
                                    u32 flags, u64 id_or_submenu, u64 new_item, int wide)
{
    u64 owner_handle = menu_handle_of(gui_process, menu);
    u32 new_type = flags & MENU_LEGACY_TYPE_MASK;
    u32 new_state = menu_state_from_flags(flags);
    u64 submenu_handle = 0u;

    if (flags & MF_POPUP) {
        if (!menu_get(gui_process, id_or_submenu) ||
            menu_contains_handle(gui_process, id_or_submenu, owner_handle)) {
            w32_set_err(ERROR_INVALID_MENU_HANDLE);
            return 0;
        }

        submenu_handle = id_or_submenu;
    }

    u32 text_offset = 0u;
    u32 text_length = 0u;

    if (!(new_type & (MFT_SEPARATOR | MFT_BITMAP | MFT_OWNERDRAW)) && new_item != 0u) {
        if (!menu_store_user_text(menu, new_item, wide, &text_offset, &text_length)) {
            return 0;
        }
    }

    item->type = new_type;
    item->state = new_state;
    item->id = (u32)id_or_submenu;
    item->submenu = submenu_handle;

    if (new_type & MFT_BITMAP) {
        item->hbmp_item = new_item;
        item->text_offset = 0u;
        item->text_length = 0u;
    } else if (new_type & MFT_OWNERDRAW) {
        item->item_data = new_item;
        item->text_offset = 0u;
        item->text_length = 0u;
    } else if (new_type & MFT_SEPARATOR) {
        item->text_offset = 0u;
        item->text_length = 0u;
    } else {
        item->text_offset = text_offset;
        item->text_length = text_length;
    }

    return 1;
}

static int menu_apply_item_info(GuiProc *gui_process, MenuObject *menu, MenuItemObject *item,
                                const WinMenuItemInfo *info, int wide)
{
    u64 owner_handle = menu_handle_of(gui_process, menu);
    u32 mask = info->mask;
    u64 new_submenu = item->submenu;

    if (mask & MIIM_SUBMENU) {
        if (info->submenu != 0u) {
            if (!menu_get(gui_process, info->submenu) ||
                menu_contains_handle(gui_process, info->submenu, owner_handle)) {
                w32_set_err(ERROR_INVALID_MENU_HANDLE);
                return 0;
            }
        }

        new_submenu = info->submenu;
    }

    int wants_text = 0;

    if (mask & MIIM_STRING) {
        wants_text = 1;
    } else if ((mask & MIIM_TYPE) && !(info->type & (MFT_SEPARATOR | MFT_BITMAP | MFT_OWNERDRAW))) {
        wants_text = 1;
    }

    u32 text_offset = 0u;
    u32 text_length = 0u;

    if (wants_text && info->type_data != 0u) {
        if (!menu_store_user_text(menu, info->type_data, wide, &text_offset, &text_length)) {
            return 0;
        }
    }

    if (mask & MIIM_FTYPE) {
        item->type = info->type & MENU_LEGACY_TYPE_MASK;
    }

    if (mask & MIIM_TYPE) {
        item->type = info->type & MENU_LEGACY_TYPE_MASK;

        if (info->type & MFT_BITMAP) {
            item->hbmp_item = info->type_data;
        } else if (info->type & MFT_SEPARATOR) {
            item->text_offset = 0u;
            item->text_length = 0u;
        }
    }

    if (wants_text) {
        item->text_offset = text_offset;
        item->text_length = text_length;
    }

    if (mask & MIIM_STATE) {
        item->state = info->state & MENU_LEGACY_STATE_MASK;
    }

    if (mask & MIIM_ID) {
        item->id = info->id;
    }

    if (mask & MIIM_SUBMENU) {
        item->submenu = new_submenu;
    }

    if (mask & MIIM_CHECKMARKS) {
        item->hbmp_checked = info->hbmp_checked;
        item->hbmp_unchecked = info->hbmp_unchecked;
    }

    if (mask & MIIM_DATA) {
        item->item_data = info->item_data;
    }

    if ((mask & MIIM_BITMAP) && info->cb_size >= (u32)sizeof(WinMenuItemInfo)) {
        item->hbmp_item = info->hbmp_item;
    }

    return 1;
}

static void menu_repaint_owners(GuiProc *gui_process, u64 menu_handle)
{
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        Win *window = &g_wins[i];

        if (window->used && window->owner == gui_process->owner && window->menu == menu_handle) {
            window->menu_bar_dirty = 1;
            win_paint_menu_bar(window);
        }
    }
}

/* ------------------------------------------- PE RT_MENU / MENUEX parser */

static int menu_template_read_u16(u64 base_va, u32 total_size, u32 *pos_io, u16 *value_out)
{
    if ((u64)*pos_io + sizeof(u16) > (u64)total_size) {
        return 0;
    }

    memcpy(value_out, (const void *)(base_va + *pos_io), sizeof *value_out);
    *pos_io += (u32)sizeof(u16);
    return 1;
}

static int menu_template_read_u32(u64 base_va, u32 total_size, u32 *pos_io, u32 *value_out)
{
    if ((u64)*pos_io + sizeof(u32) > (u64)total_size) {
        return 0;
    }

    memcpy(value_out, (const void *)(base_va + *pos_io), sizeof *value_out);
    *pos_io += (u32)sizeof(u32);
    return 1;
}

static int menu_read_template_u16_string(MenuObject *menu, MenuItemObject *item, u64 base_va,
                                         u32 total_size, u32 *pos_io)
{
    u16 local_text[MENU_ITEM_TEXT_LIMIT];
    u32 length = 0u;
    u16 code_unit = 0u;

    while (menu_template_read_u16(base_va, total_size, pos_io, &code_unit)) {
        if (code_unit == 0u) {
            return menu_store_text_units(menu, local_text, length, &item->text_offset,
                                         &item->text_length);
        }

        if (length >= MENU_ITEM_TEXT_LIMIT) {
            return 0;
        }

        local_text[length++] = code_unit;
    }

    return 0;
}

static int menu_parse_standard_items(GuiProc *gui_process, u64 menu_handle, u64 data_va,
                                     u32 data_size, u32 *pos_io, int depth)
{
    if (depth >= MENU_MAX_DEPTH) {
        return 0;
    }

    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return 0;
    }

    u16 option = 0u;

    while (menu_template_read_u16(data_va, data_size, pos_io, &option)) {
        u32 item_id = 0u;

        if (!(option & MF_POPUP)) {
            u16 raw_id = 0u;

            if (!menu_template_read_u16(data_va, data_size, pos_io, &raw_id)) {
                return 0;
            }

            item_id = (u32)raw_id;
        }

        MenuItemObject *slot = NULL;

        if (!menu_insert_slot(menu, menu->count, &slot)) {
            return 0;
        }

        if (!menu_read_template_u16_string(menu, slot, data_va, data_size, pos_io)) {
            return 0;
        }

        u32 flags = (u32)option;
        slot->type = flags & MENU_LEGACY_TYPE_MASK;
        slot->state = menu_state_from_flags(flags & ~(u32)MF_END);

        if (option & MF_POPUP) {
            u64 submenu_handle = 0u;

            if (!menu_alloc(gui_process, &submenu_handle)) {
                return 0;
            }

            slot->submenu = submenu_handle;
            slot->id = (u32)submenu_handle;

            if (!menu_parse_standard_items(gui_process, submenu_handle, data_va, data_size, pos_io,
                                           depth + 1)) {
                return 0;
            }

            menu = menu_get(gui_process, menu_handle);
        } else {
            slot->id = item_id;

            if ((option & MF_SEPARATOR) ||
                (option == 0u && item_id == 0u && slot->text_length == 0u)) {
                slot->type |= MFT_SEPARATOR;
            }
        }

        if (option & MF_END) {
            return 1;
        }
    }

    return 1;
}

static int menu_parse_ex_items(GuiProc *gui_process, u64 menu_handle, u64 data_va, u32 data_size,
                               u32 *pos_io, int depth)
{
    if (depth >= MENU_MAX_DEPTH) {
        return 0;
    }

    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return 0;
    }

    while ((u64)*pos_io + sizeof(WinMenuExTemplateItem) <= (u64)data_size) {
        WinMenuExTemplateItem item_header;
        memcpy(&item_header, (const void *)(data_va + *pos_io), sizeof item_header);
        *pos_io += (u32)sizeof(WinMenuExTemplateItem);

        MenuItemObject *slot = NULL;

        if (!menu_insert_slot(menu, menu->count, &slot)) {
            return 0;
        }

        if (!menu_read_template_u16_string(menu, slot, data_va, data_size, pos_io)) {
            return 0;
        }

        u32 aligned_pos = (*pos_io + (MENU_EX_ALIGN_BYTES - 1u)) & ~(MENU_EX_ALIGN_BYTES - 1u);

        if (aligned_pos > data_size) {
            return 0;
        }

        *pos_io = aligned_pos;
        slot->type = item_header.type & MENU_LEGACY_TYPE_MASK;
        slot->state = item_header.state & MENU_LEGACY_STATE_MASK;
        slot->id = item_header.menu_id;

        if (item_header.res_info & MFR_POPUP) {
            u32 help_id = 0u;

            if (!menu_template_read_u32(data_va, data_size, pos_io, &help_id)) {
                return 0;
            }

            u64 submenu_handle = 0u;
            MenuObject *submenu = menu_alloc(gui_process, &submenu_handle);

            if (!submenu) {
                return 0;
            }

            submenu->context_help_id = help_id;
            slot->submenu = submenu_handle;

            if (!menu_parse_ex_items(gui_process, submenu_handle, data_va, data_size, pos_io,
                                     depth + 1)) {
                return 0;
            }

            menu = menu_get(gui_process, menu_handle);
        }

        if (item_header.res_info & MFR_END) {
            return 1;
        }
    }

    return 1;
}

static u64 menu_load_from_resource(GuiProc *gui_process, u64 hinst, int is_name, const char *name,
                                   u32 resource_id)
{
    u64 data_va = 0u;
    u32 data_size = 0u;

    if (!pe_find_rsrc(hinst, RT_MENU, is_name, name, resource_id, &data_va, &data_size)) {
        w32_set_err(ERROR_RESOURCE_NAME_NOT_FOUND);
        return 0u;
    }

    if (data_size < sizeof(WinMenuTemplateHeader) || !uok(data_va, data_size, 0)) {
        w32_set_err(ERROR_INVALID_DATA);
        return 0u;
    }

    WinMenuTemplateHeader header;
    memcpy(&header, (const void *)data_va, sizeof header);

    u64 menu_handle = 0u;
    MenuObject *menu = menu_alloc(gui_process, &menu_handle);

    if (!menu) {
        return 0u;
    }

    int parsed = 0;

    if (header.version == MENU_TEMPLATE_VERSION_STANDARD) {
        u32 pos = (u32)sizeof(WinMenuTemplateHeader) + (u32)header.offset;

        if ((u64)pos <= (u64)data_size) {
            parsed =
                menu_parse_standard_items(gui_process, menu_handle, data_va, data_size, &pos, 0);
        }
    } else if (header.version == MENU_TEMPLATE_VERSION_EX) {
        if (data_size >= sizeof(WinMenuExTemplateHeader)) {
            WinMenuExTemplateHeader ex_header;
            memcpy(&ex_header, (const void *)data_va, sizeof ex_header);
            menu->context_help_id = ex_header.help_id;
            u32 pos = (u32)sizeof(WinMenuTemplateHeader) + (u32)ex_header.offset;

            if (pos >= (u32)sizeof(WinMenuExTemplateHeader) && (u64)pos <= (u64)data_size) {
                parsed = menu_parse_ex_items(gui_process, menu_handle, data_va, data_size, &pos, 0);
            }
        }
    }

    if (!parsed) {
        menu_destroy_recursive(gui_process, menu_handle, 0);
        w32_set_err(ERROR_INVALID_DATA);
        return 0u;
    }

    return menu_handle;
}

u64 menu_load_for_class(u64 hinst, u32 menu_id, const char *menu_name)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return 0u;
    }

    if (menu_name && menu_name[0] != '\0') {
        return menu_load_from_resource(gui_process, hinst, 1, menu_name, 0u);
    }

    if (menu_id != 0u) {
        return menu_load_from_resource(gui_process, hinst, 0, NULL, menu_id);
    }

    return 0u;
}

int menu_attach_initial(Win *window, u64 explicit_menu, u64 class_hinst, u32 class_menu_id,
                        const char *class_menu_name)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process || !window || window->is_child || window->msg_only) {
        return 1;
    }

    if (explicit_menu != 0u) {
        if (!menu_get(gui_process, explicit_menu)) {
            w32_set_err(ERROR_INVALID_MENU_HANDLE);
            return 0;
        }

        window->menu = explicit_menu;
        return 1;
    }

    u64 loaded = menu_load_for_class(class_hinst, class_menu_id, class_menu_name);

    if (loaded != 0u) {
        window->menu = loaded;
    }

    return 1;
}

/* ------------------------------------------- Direct kernel APIs (WoW64 + x64) */

u64 menu_get_item_info_kernel(u64 menu_handle, u32 item_key, int by_position, int wide,
                              WinMenuItemInfo *info_io)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    if (info_io->cb_size < WIN_MENU_ITEM_INFO_V4_SIZE) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, item_key, by_position, &owner_menu, &item_index)) {
        return fail(ERROR_MENU_ITEM_NOT_FOUND);
    }

    const MenuItemObject *item = &owner_menu->items[item_index];
    u32 mask = info_io->mask;

    if (mask & (MIIM_FTYPE | MIIM_TYPE)) {
        info_io->type = item->type;
    }

    if (mask & MIIM_STATE) {
        info_io->state = item->state;
    }

    if (mask & MIIM_ID) {
        info_io->id = item->id;
    }

    if (mask & MIIM_SUBMENU) {
        info_io->submenu = item->submenu;
    }

    if (mask & MIIM_CHECKMARKS) {
        info_io->hbmp_checked = item->hbmp_checked;
        info_io->hbmp_unchecked = item->hbmp_unchecked;
    }

    if (mask & MIIM_DATA) {
        info_io->item_data = item->item_data;
    }

    if ((mask & MIIM_BITMAP) && info_io->cb_size >= (u32)sizeof(WinMenuItemInfo)) {
        info_io->hbmp_item = item->hbmp_item;
    }

    if ((mask & MIIM_STRING) ||
        ((mask & MIIM_TYPE) && !(item->type & (MFT_SEPARATOR | MFT_BITMAP | MFT_OWNERDRAW)))) {
        u32 written = 0u;

        if (!menu_write_user_text(menu_item_text(owner_menu, item), item->text_length,
                                  info_io->type_data, info_io->cch, wide, &written)) {
            return fail(ERROR_NOACCESS);
        }

        info_io->cch = written;
    } else if ((mask & MIIM_TYPE) && (item->type & MFT_BITMAP)) {
        info_io->type_data = item->hbmp_item;
        info_io->cch = 0u;
    } else if (mask & MIIM_TYPE) {
        info_io->cch = 0u;
    }

    return 1u;
}

u64 menu_set_item_info_kernel(u64 menu_handle, u32 item_key, int by_position, int wide,
                              const WinMenuItemInfo *info_in)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    if (info_in->cb_size < WIN_MENU_ITEM_INFO_V4_SIZE) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, item_key, by_position, &owner_menu, &item_index)) {
        return fail(ERROR_MENU_ITEM_NOT_FOUND);
    }

    if (!menu_apply_item_info(gui_process, owner_menu, &owner_menu->items[item_index], info_in,
                              wide)) {
        return 0u;
    }

    menu_repaint_owners(gui_process, menu_handle);
    return 1u;
}

u64 menu_insert_item_kernel(u64 menu_handle, u32 item_key, int by_position, int wide,
                            const WinMenuItemInfo *info_in)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    if (info_in->cb_size < WIN_MENU_ITEM_INFO_V4_SIZE) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    MenuObject *target_menu = menu;
    u32 insert_pos = menu->count;

    if (by_position) {
        insert_pos = (item_key > menu->count) ? menu->count : item_key;
    } else if (!menu_find_by_command(gui_process, menu, item_key, &target_menu, &insert_pos)) {
        target_menu = menu;
        insert_pos = menu->count;
    }

    MenuItemObject *slot = NULL;

    if (!menu_insert_slot(target_menu, insert_pos, &slot)) {
        return 0u;
    }

    if (!menu_apply_item_info(gui_process, target_menu, slot, info_in, wide)) {
        menu_remove_slot(target_menu, insert_pos);
        return 0u;
    }

    menu_repaint_owners(gui_process, menu_handle);
    return 1u;
}

u64 menu_get_info_kernel(u64 menu_handle, WinMenuInfo *info_io)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    if (info_io->cb_size < (u32)sizeof(WinMenuInfo)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (info_io->mask & MIM_STYLE) {
        info_io->style = menu->style;
    }

    if (info_io->mask & MIM_MAXHEIGHT) {
        info_io->cy_max = menu->max_height;
    }

    if (info_io->mask & MIM_BACKGROUND) {
        info_io->hbr_back = menu->hbr_back;
    }

    if (info_io->mask & MIM_HELPID) {
        info_io->context_help_id = menu->context_help_id;
    }

    if (info_io->mask & MIM_MENUDATA) {
        info_io->menu_data = menu->menu_data;
    }

    return 1u;
}

static void menu_apply_info_recursive(GuiProc *gui_process, MenuObject *menu,
                                      const WinMenuInfo *info_in, int depth,
                                      u64 visited[MENU_VISIT_WORDS])
{
    if (!menu || depth >= MENU_MAX_DEPTH || !menu_visit_mark(gui_process, menu, visited)) {
        return;
    }

    if (info_in->mask & MIM_STYLE) {
        menu->style = info_in->style;
    }

    if (info_in->mask & MIM_MAXHEIGHT) {
        menu->max_height = info_in->cy_max;
    }

    if (info_in->mask & MIM_BACKGROUND) {
        menu->hbr_back = info_in->hbr_back;
    }

    if (info_in->mask & MIM_HELPID) {
        menu->context_help_id = info_in->context_help_id;
    }

    if (info_in->mask & MIM_MENUDATA) {
        menu->menu_data = info_in->menu_data;
    }

    if (!(info_in->mask & MIM_APPLYTOSUBMENUS)) {
        return;
    }

    for (u32 i = 0; i < menu->count; i++) {
        if (menu->items[i].submenu) {
            menu_apply_info_recursive(gui_process, menu_get(gui_process, menu->items[i].submenu),
                                      info_in, depth + 1, visited);
        }
    }
}

u64 menu_set_info_kernel(u64 menu_handle, const WinMenuInfo *info_in)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, menu_handle);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    if (info_in->cb_size < (u32)sizeof(WinMenuInfo)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 visited[MENU_VISIT_WORDS];
    memset(visited, 0, sizeof visited);
    menu_apply_info_recursive(gui_process, menu, info_in, 0, visited);
    return 1u;
}

/* ------------------------------------------- Win32 user32 exports */

u64 CreateMenu(u64 *a)
{
    (void)a;
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    u64 handle = 0u;
    return menu_alloc(gui_process, &handle) ? handle : 0u;
}

u64 CreatePopupMenu(u64 *a)
{
    (void)a;
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    u64 handle = 0u;
    return menu_alloc(gui_process, &handle) ? handle : 0u;
}

u64 DestroyMenu(u64 *a)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process || !menu_destroy_recursive(gui_process, a[0], 0)) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    return 1u;
}

static u64 load_menu_impl(u64 *a, int wide)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (a[1] == 0u) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (IS_INTRESOURCE(a[1])) {
        return menu_load_from_resource(gui_process, a[0], 0, NULL, (u32)a[1]);
    }

    char resource_name[MENU_RESOURCE_NAME_CAPACITY];

    if (w32_ucopy(a[1], wide, resource_name, sizeof resource_name) < 0) {
        return fail(ERROR_NOACCESS);
    }

    return menu_load_from_resource(gui_process, a[0], 1, resource_name, 0u);
}

u64 LoadMenuA(u64 *a) { return load_menu_impl(a, 0); }

u64 LoadMenuW(u64 *a) { return load_menu_impl(a, 1); }

static u64 menu_create_default_system_menu(GuiProc *gui_process)
{
    static const struct {
        u32 id;
        const char *label;
    } k_system_items[] = {
        {SC_RESTORE, "&Restore"},     {SC_MOVE, "&Move"},         {SC_SIZE, "&Size"},
        {SC_MINIMIZE, "Mi&nimize"},   {SC_MAXIMIZE, "Ma&ximize"}, {0u, NULL},
        {SC_CLOSE, "&Close\tAlt+F4"},
    };

    u64 handle = 0u;
    MenuObject *menu = menu_alloc(gui_process, &handle);

    if (!menu) {
        return 0u;
    }

    for (usize i = 0; i < ARRAY_LEN(k_system_items); i++) {
        MenuItemObject *slot = NULL;

        if (!menu_insert_slot(menu, menu->count, &slot)) {
            menu_destroy_recursive(gui_process, handle, 0);
            return 0u;
        }

        if (!k_system_items[i].label) {
            slot->type = MFT_SEPARATOR;
        } else {
            u16 wide_label[MENU_SYSTEM_LABEL_CAPACITY];
            win_copy_ascii_to_u16(k_system_items[i].label, wide_label, MENU_SYSTEM_LABEL_CAPACITY);
            u32 length = (u32)kstrlen(k_system_items[i].label);
            slot->id = k_system_items[i].id;

            if (!menu_store_text_units(menu, wide_label, length, &slot->text_offset,
                                       &slot->text_length)) {
                menu_destroy_recursive(gui_process, handle, 0);
                return 0u;
            }
        }
    }

    return handle;
}

u64 GetSystemMenu(u64 *a)
{
    Win *window = win_live(a[0]);
    GuiProc *gui_process = gp_get();

    if (!window || !gui_process || window->is_child) {
        return 0u;
    }

    int revert = (u32)a[1] != 0u;

    if (revert) {
        if (window->system_menu != 0u) {
            u64 old_system_menu = window->system_menu;
            window->system_menu = 0u;
            menu_destroy_recursive(gui_process, old_system_menu, 0);
        }

        return 0u;
    }

    if (window->system_menu == 0u) {
        window->system_menu = menu_create_default_system_menu(gui_process);
    }

    return window->system_menu;
}

static u64 insert_menu_impl(u64 *a, int wide)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    u32 pos_key = (u32)a[1];
    u32 flags = (u32)a[2];
    int by_position = (flags & MF_BYPOSITION) != 0u;
    MenuObject *target_menu = menu;
    u32 insert_pos = menu->count;

    if (by_position) {
        insert_pos = (pos_key > menu->count) ? menu->count : pos_key;
    } else if (!menu_find_by_command(gui_process, menu, pos_key, &target_menu, &insert_pos)) {
        return fail(ERROR_MENU_ITEM_NOT_FOUND);
    }

    MenuItemObject *slot = NULL;

    if (!menu_insert_slot(target_menu, insert_pos, &slot)) {
        return 0u;
    }

    if (!menu_apply_legacy_fields(gui_process, target_menu, slot, flags, a[3], a[4], wide)) {
        menu_remove_slot(target_menu, insert_pos);
        return 0u;
    }

    menu_repaint_owners(gui_process, a[0]);
    return 1u;
}

u64 InsertMenuA(u64 *a) { return insert_menu_impl(a, 0); }

u64 InsertMenuW(u64 *a) { return insert_menu_impl(a, 1); }

static u64 append_menu_impl(u64 *a, int wide)
{
    u64 insert_args[] = {a[0], (u32)-1, (u32)a[1] | MF_BYPOSITION, a[2], a[3]};
    return insert_menu_impl(insert_args, wide);
}

u64 AppendMenuA(u64 *a) { return append_menu_impl(a, 0); }

u64 AppendMenuW(u64 *a) { return append_menu_impl(a, 1); }

static u64 modify_menu_impl(u64 *a, int wide)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    u32 pos_key = (u32)a[1];
    u32 flags = (u32)a[2];
    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, pos_key, (flags & MF_BYPOSITION) != 0u, &owner_menu,
                        &item_index)) {
        return fail(ERROR_MENU_ITEM_NOT_FOUND);
    }

    u64 old_submenu = owner_menu->items[item_index].submenu;

    if (!menu_apply_legacy_fields(gui_process, owner_menu, &owner_menu->items[item_index], flags,
                                  a[3], a[4], wide)) {
        return 0u;
    }

    if (old_submenu != 0u && old_submenu != owner_menu->items[item_index].submenu) {
        menu_destroy_recursive(gui_process, old_submenu, 0);
    }

    menu_repaint_owners(gui_process, a[0]);
    return 1u;
}

u64 ModifyMenuA(u64 *a) { return modify_menu_impl(a, 0); }

u64 ModifyMenuW(u64 *a) { return modify_menu_impl(a, 1); }

static u64 remove_or_delete_menu(u64 *a, int destroy_submenu)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, (u32)a[1], ((u32)a[2] & MF_BYPOSITION) != 0u,
                        &owner_menu, &item_index)) {
        return fail(ERROR_MENU_ITEM_NOT_FOUND);
    }

    u64 submenu_handle = owner_menu->items[item_index].submenu;
    menu_remove_slot(owner_menu, item_index);

    if (destroy_submenu && submenu_handle != 0u) {
        menu_destroy_recursive(gui_process, submenu_handle, 0);
    }

    menu_repaint_owners(gui_process, a[0]);
    return 1u;
}

u64 RemoveMenu(u64 *a) { return remove_or_delete_menu(a, 0); }

u64 DeleteMenu(u64 *a) { return remove_or_delete_menu(a, 1); }

u64 GetSubMenu(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);
    u32 pos = (u32)a[1];

    if (!menu || pos >= menu->count) {
        return 0u;
    }

    return menu->items[pos].submenu;
}

u64 GetMenuItemCount(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        w32_set_err(ERROR_INVALID_MENU_HANDLE);
        return (u64)(i64)-1;
    }

    return (u64)menu->count;
}

u64 GetMenuItemID(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);
    u32 pos = (u32)a[1];

    if (!menu || pos >= menu->count || menu->items[pos].submenu != 0u) {
        return (u64)(u32)-1;
    }

    return (u64)menu->items[pos].id;
}

u64 GetMenuState(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return (u64)(u32)-1;
    }

    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, (u32)a[1], ((u32)a[2] & MF_BYPOSITION) != 0u,
                        &owner_menu, &item_index)) {
        return (u64)(u32)-1;
    }

    const MenuItemObject *item = &owner_menu->items[item_index];
    u32 low_flags = (item->type | item->state) & MENU_WORD_MASK;

    if (item->submenu != 0u) {
        MenuObject *submenu = menu_get(gui_process, item->submenu);
        u32 submenu_count = submenu ? (submenu->count & MENU_STATE_LOW_MASK) : 0u;
        return (u64)((submenu_count << MENU_STATE_POPUP_COUNT_SHIFT) |
                     ((low_flags | MF_POPUP) & MENU_STATE_LOW_MASK));
    }

    return (u64)low_flags;
}

static u64 get_menu_string_impl(u64 *a, int wide)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return 0u;
    }

    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, (u32)a[1], ((u32)a[4] & MF_BYPOSITION) != 0u,
                        &owner_menu, &item_index)) {
        return 0u;
    }

    const MenuItemObject *item = &owner_menu->items[item_index];
    u32 written = 0u;

    if (!menu_write_user_text(menu_item_text(owner_menu, item), item->text_length, a[2], (u32)a[3],
                              wide, &written)) {
        return fail(ERROR_NOACCESS);
    }

    return (u64)written;
}

u64 GetMenuStringA(u64 *a) { return get_menu_string_impl(a, 0); }

u64 GetMenuStringW(u64 *a) { return get_menu_string_impl(a, 1); }

static int menu_copy_info_from_user(u64 user_ptr, WinMenuItemInfo *info_out, u32 *copy_bytes_out)
{
    if (!uok(user_ptr, WIN_MENU_ITEM_INFO_V4_SIZE, 0)) {
        w32_set_err(ERROR_NOACCESS);
        return 0;
    }

    u32 cb_size = ((const WinMenuItemInfo *)user_ptr)->cb_size;

    if (cb_size < WIN_MENU_ITEM_INFO_V4_SIZE || !uok(user_ptr, cb_size, 0)) {
        w32_set_err(ERROR_INVALID_PARAMETER);
        return 0;
    }

    memset(info_out, 0, sizeof *info_out);
    u32 copy_bytes =
        cb_size > (u32)sizeof(WinMenuItemInfo) ? (u32)sizeof(WinMenuItemInfo) : cb_size;
    memcpy(info_out, (const void *)user_ptr, copy_bytes);
    info_out->cb_size = cb_size;

    if (copy_bytes_out) {
        *copy_bytes_out = copy_bytes;
    }

    return 1;
}

static u64 get_menu_item_info_impl(u64 *a, int wide)
{
    WinMenuItemInfo info;
    u32 copy_bytes = 0u;

    if (!menu_copy_info_from_user(a[3], &info, &copy_bytes)) {
        return 0u;
    }

    if (!uok(a[3], copy_bytes, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!menu_get_item_info_kernel(a[0], (u32)a[1], (u32)a[2] != 0u, wide, &info)) {
        return 0u;
    }

    memcpy((void *)a[3], &info, copy_bytes);
    return 1u;
}

u64 GetMenuItemInfoA(u64 *a) { return get_menu_item_info_impl(a, 0); }

u64 GetMenuItemInfoW(u64 *a) { return get_menu_item_info_impl(a, 1); }

static u64 set_menu_item_info_impl(u64 *a, int wide)
{
    WinMenuItemInfo info;

    if (!menu_copy_info_from_user(a[3], &info, NULL)) {
        return 0u;
    }

    return menu_set_item_info_kernel(a[0], (u32)a[1], (u32)a[2] != 0u, wide, &info);
}

u64 SetMenuItemInfoA(u64 *a) { return set_menu_item_info_impl(a, 0); }

u64 SetMenuItemInfoW(u64 *a) { return set_menu_item_info_impl(a, 1); }

static u64 insert_menu_item_impl(u64 *a, int wide)
{
    WinMenuItemInfo info;

    if (!menu_copy_info_from_user(a[3], &info, NULL)) {
        return 0u;
    }

    return menu_insert_item_kernel(a[0], (u32)a[1], (u32)a[2] != 0u, wide, &info);
}

u64 InsertMenuItemA(u64 *a) { return insert_menu_item_impl(a, 0); }

u64 InsertMenuItemW(u64 *a) { return insert_menu_item_impl(a, 1); }

u64 CheckMenuItem(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return (u64)(u32)-1;
    }

    u32 flags = (u32)a[2];
    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, (u32)a[1], (flags & MF_BYPOSITION) != 0u, &owner_menu,
                        &item_index)) {
        return (u64)(u32)-1;
    }

    MenuItemObject *item = &owner_menu->items[item_index];
    u32 previous = (item->state & MFS_CHECKED) ? MF_CHECKED : MF_UNCHECKED;

    if (flags & MF_CHECKED) {
        item->state |= MFS_CHECKED;
    } else {
        item->state &= ~MFS_CHECKED;
    }

    menu_repaint_owners(gui_process, a[0]);
    return (u64)previous;
}

u64 EnableMenuItem(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return (u64)(u32)-1;
    }

    u32 flags = (u32)a[2];
    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, (u32)a[1], (flags & MF_BYPOSITION) != 0u, &owner_menu,
                        &item_index)) {
        return (u64)(u32)-1;
    }

    MenuItemObject *item = &owner_menu->items[item_index];
    u32 previous = (item->state & MFS_GRAYED) ? MF_GRAYED : MF_ENABLED;

    if ((flags & (MF_GRAYED | MF_DISABLED)) != 0u) {
        item->state |= MFS_GRAYED;
    } else {
        item->state &= ~MFS_GRAYED;
    }

    menu_repaint_owners(gui_process, a[0]);
    return (u64)previous;
}

static int menu_set_radio_item(MenuItemObject *item, int selected)
{
    if (selected) {
        item->type |= MFT_RADIOCHECK;
        item->state |= MFS_CHECKED;
        return 1;
    }

    item->type &= ~MFT_RADIOCHECK;
    item->state &= ~MFS_CHECKED;
    return 0;
}

static int menu_check_radio_by_command(GuiProc *gui_process, MenuObject *menu, u32 first, u32 last,
                                       u32 checked, int depth, u64 visited[MENU_VISIT_WORDS])
{
    if (!menu || depth >= MENU_MAX_DEPTH || !menu_visit_mark(gui_process, menu, visited)) {
        return 0;
    }

    int matched = 0;

    for (u32 i = 0; i < menu->count; i++) {
        u32 item_id = menu->items[i].id;

        if (menu->items[i].submenu == 0u && item_id >= first && item_id <= last) {
            if (menu_set_radio_item(&menu->items[i], item_id == checked)) {
                matched = 1;
            }
        }
    }

    for (u32 i = 0; i < menu->count; i++) {
        if (menu->items[i].submenu != 0u) {
            MenuObject *submenu = menu_get(gui_process, menu->items[i].submenu);

            if (menu_check_radio_by_command(gui_process, submenu, first, last, checked, depth + 1,
                                            visited)) {
                matched = 1;
            }
        }
    }

    return matched;
}

u64 CheckMenuRadioItem(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    u32 first = (u32)a[1];
    u32 last = (u32)a[2];
    u32 checked = (u32)a[3];
    int by_position = ((u32)a[4] & MF_BYPOSITION) != 0u;
    int matched = 0;

    if (by_position) {
        if (first > last || first >= menu->count) {
            return fail(ERROR_MENU_ITEM_NOT_FOUND);
        }

        u32 end = last < menu->count ? last : (menu->count - 1u);

        for (u32 i = first; i <= end; i++) {
            if (menu_set_radio_item(&menu->items[i], i == checked)) {
                matched = 1;
            }
        }
    } else {
        u64 visited[MENU_VISIT_WORDS];
        memset(visited, 0, sizeof visited);
        matched = menu_check_radio_by_command(gui_process, menu, first, last, checked, 0, visited);
    }

    if (!matched) {
        return fail(ERROR_MENU_ITEM_NOT_FOUND);
    }

    menu_repaint_owners(gui_process, a[0]);
    return 1u;
}

u64 SetMenuItemBitmaps(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, (u32)a[1], ((u32)a[2] & MF_BYPOSITION) != 0u,
                        &owner_menu, &item_index)) {
        return fail(ERROR_MENU_ITEM_NOT_FOUND);
    }

    owner_menu->items[item_index].hbmp_unchecked = a[3];
    owner_menu->items[item_index].hbmp_checked = a[4];
    return 1u;
}

u64 GetMenuCheckMarkDimensions(u64 *a)
{
    (void)a;
    return ((u64)MENU_POPUP_CHECK_SIZE << MENU_CHECK_MARK_SHIFT) | (u64)MENU_POPUP_CHECK_SIZE;
}

u64 GetMenuInfo(u64 *a)
{
    if (!uok(a[1], sizeof(WinMenuInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    WinMenuInfo info;
    memcpy(&info, (const void *)a[1], sizeof info);

    if (!menu_get_info_kernel(a[0], &info)) {
        return 0u;
    }

    memcpy((void *)a[1], &info, sizeof info);
    return 1u;
}

u64 SetMenuInfo(u64 *a)
{
    if (!uok(a[1], sizeof(WinMenuInfo), 0)) {
        return fail(ERROR_NOACCESS);
    }

    WinMenuInfo info;
    memcpy(&info, (const void *)a[1], sizeof info);
    return menu_set_info_kernel(a[0], &info);
}

u64 SetMenuDefaultItem(u64 *a)
{
    GuiProc *gui_process = gp_get();
    MenuObject *menu = menu_get(gui_process, a[0]);

    if (!menu) {
        return fail(ERROR_INVALID_MENU_HANDLE);
    }

    u32 item_key = (u32)a[1];
    int by_position = (u32)a[2] != 0u;

    for (u32 i = 0; i < menu->count; i++) {
        menu->items[i].state &= ~MFS_DEFAULT;
    }

    if (item_key == (u32)-1) {
        return 1u;
    }

    MenuObject *owner_menu = NULL;
    u32 item_index = 0u;

    if (!menu_find_item(gui_process, menu, item_key, by_position, &owner_menu, &item_index)) {
        return fail(ERROR_MENU_ITEM_NOT_FOUND);
    }

    owner_menu->items[item_index].state |= MFS_DEFAULT;
    return 1u;
}

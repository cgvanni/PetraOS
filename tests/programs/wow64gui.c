/* wow64gui.c -- 32-bit (WoW64) Win32 GUI verification program for PetraOS.
 * Exercises RegisterClassExW, CreateWindowExW (CREATESTRUCT32), __stdcall WndProc
 * kernel->user32 callbacks, WM_PAINT/BeginPaint/FillRect/TextOutW/EndPaint,
 * SetTimer/WM_TIMER, GetMessageW/TranslateMessage/DispatchMessageW, PostQuitMessage,
 * dialog templates, built-in control subclassing, combo/listbox controls, and
 * 32-bit modal common dialogs (--modal).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "compat_ordinals.h"
#include "test_icon_resource.h"

#define MAGIC_CREATE_PARAM ((LPVOID)0x13572468u)
#define PAINT_TIMER_ID     1u
#define PAINT_TIMER_MS     60u

#define DLG_ATOM_MARKER    0xFFFFu
#define DLG_CLASS_EDIT     0x0081u
#define DLG_CLASS_COMBOBOX 0x0085u

#define WM_TEST_DIALOG_HOOK    (WM_USER + 7u)
#define WM_TEST_CUSTOM_CONTROL (WM_USER + 9u)
#define WM_TEST_SUBCLASS_PING  (WM_USER + 11u)
#define CUSTOM_CONTROL_REPLY   77
#define TEST_ACCEL_COMMAND_32  41001
#define TEST_KEY_DOWN_MASK     0x80
#define TEST_KEY_STATE_BYTES   256
#define TEST_SUBCLASS_ID_32    55u
#define TEST_SUBCLASS_REF_32   0x40u
#define TEST_SUBCLASS_BASE_32  12

#define CTRL_ID_DIALOG_COMBO_LIST  101
#define CTRL_ID_DIALOG_EDIT        102
#define CTRL_ID_DIALOG_COMBO_EDIT  103
#define CTRL_ID_LISTVIEW_ALIAS     201
#define CTRL_ID_COMBO_DROPDOWNLIST 202
#define CTRL_ID_COMBO_DROPDOWN     203
#define CTRL_ID_SCROLL_LISTBOX     204
#define CTRL_ID_CUSTOM_COMBO       205
#define CTRL_ID_SHORT_LISTBOX      206
#define CTRL_ID_CUSTOM_DIALOG_ITEM 301

#define LANG_ID_ENGLISH_US 1033
#define LANG_ID_FRENCH_FR  1036

#define WINDOW_EXTRA_BYTES        32
#define WINDOW_EXTRA_SLOT0_OFFSET 0
#define WINDOW_EXTRA_SLOT4_OFFSET 16
#define WINDOW_EXTRA_VALUE_SLOT0  0x11112222
#define WINDOW_EXTRA_VALUE_SLOT4  0x33445566
#define DIALOG_USER_TEST_VALUE    0x55AA1234

#define COLLAPSED_COMBO_MAX_HEIGHT 40
#define SHORT_LISTBOX_HEIGHT       30
#define LISTBOX_HIGHLIGHT_COLOR    RGB(0x1E, 0x66, 0xF5)
#define SCROLL_LISTBOX_ITEMS       8
#define SCROLL_DOWN_STEPS          5

#define STACK_CANARY_TIMEOUT 0xDEADBEEFu
#define STACK_CANARY_MSGBOX  0xCAFE1111u
#define STACK_CANARY_OPEN    0xCAFE2222u
#define STACK_CANARY_SAVE    0xCAFE3333u
#define STACK_CANARY_BROWSE  0xCAFE4444u

#define EXPECTED_OPEN_FILE_OFFSET 3u
#define EXPECTED_OPEN_EXT_OFFSET  10u
#define EXPECTED_SAVE_FILE_OFFSET 3u
#define EXPECTED_SAVE_EXT_OFFSET  11u
#define EXPECTED_SAVE_FILTER_IDX  2u
#define EXPECTED_TITLE_LENGTH     12
#define EXPECTED_SUBCLASS_LEN     5

enum {
    EXIT_OK = 0,
    EXIT_REGISTER_CLASS_FAILED = 10,
    EXIT_CREATE_WINDOW_FAILED = 11,
    EXIT_MISSING_NCCREATE = 20,
    EXIT_MISSING_CREATE = 21,
    EXIT_BAD_CREATE_PARAM = 22,
    EXIT_MISSING_PAINT = 23,
    EXIT_MISSING_TIMER = 24,
    EXIT_DIALOG_OR_TEXT_CHECK_FAILED = 25,
    EXIT_MODAL_MSGBOX_FAILED = 31,
    EXIT_MODAL_OPEN_FAILED = 32,
    EXIT_MODAL_SAVE_FAILED = 33,
    EXIT_MODAL_BROWSE_FAILED = 34,
    EXIT_MODAL_MAPPING_SETUP_FAILED = 35,
};

typedef struct OpenFileName32W {
    DWORD lStructSize;
    HWND hwndOwner;
    HINSTANCE hInstance;
    LPCWSTR lpstrFilter;
    LPWSTR lpstrCustomFilter;
    DWORD nMaxCustFilter;
    DWORD nFilterIndex;
    LPWSTR lpstrFile;
    DWORD nMaxFile;
    LPWSTR lpstrFileTitle;
    DWORD nMaxFileTitle;
    LPCWSTR lpstrInitialDir;
    LPCWSTR lpstrTitle;
    DWORD Flags;
    WORD nFileOffset;
    WORD nFileExtension;
    LPCWSTR lpstrDefExt;
    LPARAM lCustData;
    LPVOID lpfnHook;
    LPCWSTR lpTemplateName;
    LPVOID pvReserved;
    DWORD dwReserved;
    DWORD FlagsEx;
} OpenFileName32W;

typedef char check_open_file_name_32_size[sizeof(OpenFileName32W) == 88 ? 1 : -1];

typedef struct BrowseInfo32W {
    HWND hwndOwner;
    LPCVOID pidlRoot;
    LPWSTR pszDisplayName;
    LPCWSTR lpszTitle;
    UINT ulFlags;
    LPVOID lpfn;
    LPARAM lParam;
    int iImage;
} BrowseInfo32W;

typedef char check_browse_info_32_size[sizeof(BrowseInfo32W) == 32 ? 1 : -1];

static int g_saw_nccreate = 0;
static int g_saw_create = 0;
static int g_saw_paint = 0;
static int g_saw_timer = 0;
static int g_create_param_ok = 0;
static int g_window_text_ok = 0;
static int g_dialog_checks_ok = 0;
static int g_subclass_saw_settext = 0;
static WNDPROC g_original_edit_proc = NULL;
static int g_dialog_paint_seen = 0;
static int g_dialog_hook_seen = 0;
static int g_combo_selchange_count = 0;
static int g_custom_combo_created = 0;
static int g_custom_combo_dialog_reply = 0;

static int string_contains(const char *haystack, const char *needle)
{
    for (const char *cursor = haystack; *cursor; cursor++) {
        const char *left = cursor;
        const char *right = needle;
        while (*left && *right && *left == *right) {
            left++;
            right++;
        }

        if (!*right) {
            return 1;
        }
    }

    return 0;
}

static int wide_strings_equal_nocase(const WCHAR *first, const WCHAR *second)
{
    while (*first && *second) {
        WCHAR left_char = (*first >= L'A' && *first <= L'Z') ? (WCHAR)(*first + 32) : *first;
        WCHAR right_char = (*second >= L'A' && *second <= L'Z') ? (WCHAR)(*second + 32) : *second;

        if (left_char != right_char) {
            return 0;
        }

        first++;
        second++;
    }

    return *first == 0 && *second == 0;
}

static BYTE *align_template_cursor(BYTE *base, BYTE *cursor)
{
    ULONG_PTR offset = (ULONG_PTR)(cursor - base);
    ULONG_PTR aligned = (offset + 3u) & ~3u;
    return base + aligned;
}

static BYTE *append_dialog_item_ordinal(BYTE *base, BYTE *cursor, DWORD style, short x, short y,
                                        short width, short height, WORD control_id,
                                        WORD class_ordinal)
{
    cursor = align_template_cursor(base, cursor);
    DLGITEMTEMPLATE *item = (DLGITEMTEMPLATE *)cursor;
    item->style = style;
    item->x = x;
    item->y = y;
    item->cx = width;
    item->cy = height;
    item->id = control_id;
    cursor += sizeof(DLGITEMTEMPLATE);

    *(WORD *)cursor = DLG_ATOM_MARKER;
    cursor += sizeof(WORD);
    *(WORD *)cursor = class_ordinal;
    cursor += sizeof(WORD);
    *(WORD *)cursor = 0; /* empty title */
    cursor += sizeof(WORD);
    *(WORD *)cursor = 0; /* no creation data */
    cursor += sizeof(WORD);
    return cursor;
}

static BYTE *append_dialog_item_class_name(BYTE *base, BYTE *cursor, DWORD style, short x, short y,
                                           short width, short height, WORD control_id,
                                           const WCHAR *class_name)
{
    cursor = align_template_cursor(base, cursor);
    DLGITEMTEMPLATE *item = (DLGITEMTEMPLATE *)cursor;
    item->style = style;
    item->x = x;
    item->y = y;
    item->cx = width;
    item->cy = height;
    item->id = control_id;
    cursor += sizeof(DLGITEMTEMPLATE);

    for (int index = 0;; index++) {
        *(WCHAR *)cursor = class_name[index];
        cursor += sizeof(WCHAR);

        if (class_name[index] == 0) {
            break;
        }
    }

    *(WORD *)cursor = 0; /* empty title */
    cursor += sizeof(WORD);
    *(WORD *)cursor = 0; /* no creation data */
    cursor += sizeof(WORD);
    return cursor;
}

static LRESULT CALLBACK custom_combo_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_CREATE) {
        g_custom_combo_created = 1;
    }

    if (message == WM_TEST_CUSTOM_CONTROL) {
        g_custom_combo_dialog_reply = 1;
        return CUSTOM_CONTROL_REPLY;
    }

    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static LRESULT CALLBACK edit_subclass_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_SETTEXT) {
        g_subclass_saw_settext = 1;
    }

    return CallWindowProcW(g_original_edit_proc, hwnd, message, wparam, lparam);
}

static INT_PTR CALLBACK hooked_dialog_proc(HWND dialog_hwnd, UINT message, WPARAM wparam,
                                           LPARAM lparam)
{
    (void)dialog_hwnd;
    (void)wparam;
    (void)lparam;

    if (message == WM_TEST_DIALOG_HOOK) {
        g_dialog_hook_seen = 1;
        return 1;
    }

    return 0;
}

static INT_PTR CALLBACK test_dialog_proc(HWND dialog_hwnd, UINT message, WPARAM wparam,
                                         LPARAM lparam)
{
    (void)dialog_hwnd;
    (void)lparam;

    if (message == WM_INITDIALOG) {
        return TRUE;
    }

    if (message == WM_PAINT) {
        g_dialog_paint_seen = 1;
    }

    if (message == WM_COMMAND && LOWORD(wparam) == CTRL_ID_DIALOG_COMBO_LIST &&
        HIWORD(wparam) == CBN_SELCHANGE) {
        g_combo_selchange_count++;
    }

    return FALSE;
}

/* Check dialog COMBOBOX (CBS_DROPDOWNLIST) messages, click/double-click cycling,
   arrow-key selection, GetWindowTextW, GetClassNameW, and editable CBS_DROPDOWN. */
static int check_dialog_combo_controls(HWND dialog_hwnd)
{
    HWND combo_list_hwnd = GetDlgItem(dialog_hwnd, CTRL_ID_DIALOG_COMBO_LIST);
    int combo_list_ok = 0;

    if (combo_list_hwnd) {
        LRESULT english_index = SendMessageW(combo_list_hwnd, CB_ADDSTRING, 0, (LPARAM)L"English");
        LRESULT french_index = SendMessageW(combo_list_hwnd, CB_ADDSTRING, 0, (LPARAM)L"French");
        SendMessageW(combo_list_hwnd, CB_SETITEMDATA, (WPARAM)english_index, LANG_ID_ENGLISH_US);
        SendMessageW(combo_list_hwnd, CB_SETITEMDATA, (WPARAM)french_index, LANG_ID_FRENCH_FR);
        SendMessageW(combo_list_hwnd, CB_SETCURSEL, (WPARAM)english_index, 0);

        LRESULT current_sel = SendMessageW(combo_list_hwnd, CB_GETCURSEL, 0, 0);
        LRESULT item_data = SendMessageW(combo_list_hwnd, CB_GETITEMDATA, (WPARAM)current_sel, 0);
        LRESULT found_index =
            SendMessageW(combo_list_hwnd, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)L"French");
        LRESULT item_count =
            SendDlgItemMessageW(dialog_hwnd, CTRL_ID_DIALOG_COMBO_LIST, CB_GETCOUNT, 0, 0);

        WCHAR combo_text[32] = {0};
        GetWindowTextW(combo_list_hwnd, combo_text, 32);

        WCHAR combo_class[32] = {0};
        GetClassNameW(combo_list_hwnd, combo_class, 32);

        g_combo_selchange_count = 0;
        SendMessageW(combo_list_hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(4, 4));
        LRESULT after_first_click = SendMessageW(combo_list_hwnd, CB_GETCURSEL, 0, 0);
        SendMessageW(combo_list_hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(4, 4));
        LRESULT after_second_click = SendMessageW(combo_list_hwnd, CB_GETCURSEL, 0, 0);
        int click_notified_twice = (g_combo_selchange_count == 2);

        SendMessageW(combo_list_hwnd, WM_KEYDOWN, VK_DOWN, 0);
        LRESULT after_down_key = SendMessageW(combo_list_hwnd, CB_GETCURSEL, 0, 0);
        SendMessageW(combo_list_hwnd, WM_KEYDOWN, VK_UP, 0);
        LRESULT after_up_key = SendMessageW(combo_list_hwnd, CB_GETCURSEL, 0, 0);

        combo_list_ok = (current_sel == 0 && item_data == LANG_ID_ENGLISH_US && found_index == 1 &&
                         item_count == 2 && wide_strings_equal_nocase(combo_text, L"English") &&
                         wide_strings_equal_nocase(combo_class, L"COMBOBOX") &&
                         after_first_click == 1 && after_second_click == 0 &&
                         click_notified_twice && after_down_key == 1 && after_up_key == 0);
    }

    HWND editable_combo_hwnd = GetDlgItem(dialog_hwnd, CTRL_ID_DIALOG_COMBO_EDIT);
    int editable_combo_ok = 0;

    if (editable_combo_hwnd) {
        SendDlgItemMessageW(dialog_hwnd, CTRL_ID_DIALOG_COMBO_EDIT, WM_SETTEXT, 0,
                            (LPARAM)L"Typed");
        WCHAR edit_text[32] = {0};
        SendDlgItemMessageW(dialog_hwnd, CTRL_ID_DIALOG_COMBO_EDIT, WM_GETTEXT, 32,
                            (LPARAM)edit_text);
        editable_combo_ok = wide_strings_equal_nocase(edit_text, L"Typed");
    }

    return combo_list_ok && editable_combo_ok;
}

/* Check CreateWindowExW("COMBOBOX") height clamping, CBS_DROPDOWN editability without
   ES_READONLY/ES_PASSWORD aliasing, and PetraUiTreeQuery non-masking for both control
   text and GDI TextOutW text logging. */
static int check_standalone_combo_boxes(HINSTANCE instance, HWND parent_hwnd)
{
    int dropdown_list_ok = 0;
    int dropdown_edit_ok = 0;

    HWND dropdown_list_hwnd = CreateWindowExW(
        0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST, 0, 0, 120, 200, parent_hwnd,
        (HMENU)(ULONG_PTR)CTRL_ID_COMBO_DROPDOWNLIST, instance, NULL);
    if (dropdown_list_hwnd) {
        RECT client_rect = {0};
        GetClientRect(dropdown_list_hwnd, &client_rect);
        LRESULT added_index = SendMessageW(dropdown_list_hwnd, CB_ADDSTRING, 0, (LPARAM)L"Alpha");
        dropdown_list_ok = (client_rect.bottom < COLLAPSED_COMBO_MAX_HEIGHT && added_index == 0);
        DestroyWindow(dropdown_list_hwnd);
    }

    HWND dropdown_edit_hwnd = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWN | CBS_DISABLENOSCROLL | CBS_OWNERDRAWVARIABLE, 0, 30,
        120, 200, parent_hwnd, (HMENU)(ULONG_PTR)CTRL_ID_COMBO_DROPDOWN, instance, NULL);
    if (dropdown_edit_hwnd) {
        RECT client_rect = {0};
        GetClientRect(dropdown_edit_hwnd, &client_rect);
        SendMessageW(dropdown_edit_hwnd, WM_CHAR, (WPARAM)L'A', 0);
        SendMessageW(dropdown_edit_hwnd, WM_CHAR, (WPARAM)L'B', 0);

        WCHAR typed_text[32] = {0};
        SendMessageW(dropdown_edit_hwnd, WM_GETTEXT, 32, (LPARAM)typed_text);

        int ui_tree_unmasked = 0;

        HWND popup_combo_hwnd = CreateWindowExW(
            0, L"COMBOBOX", L"", WS_POPUP | WS_VISIBLE | CBS_DROPDOWN | CBS_OWNERDRAWVARIABLE, 40,
            40, 120, 24, NULL, NULL, instance, NULL);
        if (popup_combo_hwnd) {
            HDC combo_dc = GetDC(popup_combo_hwnd);
            if (combo_dc) {
                TextOutW(combo_dc, 2, 2, L"DC_OK", 5);
                ReleaseDC(popup_combo_hwnd, combo_dc);
            }
        }

        typedef DWORD(WINAPI * UiTreeQueryFn)(DWORD, char *, DWORD);
        HMODULE user32_module = GetModuleHandleA("user32.dll");
        UiTreeQueryFn query_ui_tree =
            user32_module ? (UiTreeQueryFn)GetProcAddress(user32_module, "PetraUiTreeQuery") : NULL;

        if (query_ui_tree) {
            static char ui_tree_json[8192];
            memset(ui_tree_json, 0, sizeof ui_tree_json);
            query_ui_tree(0, ui_tree_json, sizeof ui_tree_json - 1);
            ui_tree_unmasked = string_contains(ui_tree_json, "\"text\":\"AB\"") &&
                               string_contains(ui_tree_json, "\"text\":\"DC_OK\"") &&
                               !string_contains(ui_tree_json, "****");
        }

        if (popup_combo_hwnd) {
            DestroyWindow(popup_combo_hwnd);
        }

        dropdown_edit_ok = (client_rect.bottom < COLLAPSED_COMBO_MAX_HEIGHT &&
                            wide_strings_equal_nocase(typed_text, L"AB") && ui_tree_unmasked);
        DestroyWindow(dropdown_edit_hwnd);
    }

    return dropdown_list_ok && dropdown_edit_ok;
}

/* Check that an app-registered ComboBoxEx32 class is not overridden by built-in
   common-control aliases in CreateWindowExW or dialog templates. */
static int check_custom_registered_combo_class(HINSTANCE instance, HWND parent_hwnd)
{
    WNDCLASSW custom_class;
    memset(&custom_class, 0, sizeof custom_class);
    custom_class.lpfnWndProc = custom_combo_proc;
    custom_class.hInstance = instance;
    custom_class.lpszClassName = L"ComboBoxEx32";

    if (!RegisterClassW(&custom_class)) {
        return 0;
    }

    g_custom_combo_created = 0;
    int create_window_ok = 0;

    HWND custom_window_hwnd =
        CreateWindowExW(0, L"ComboBoxEx32", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWN, 0, 0, 80,
                        120, parent_hwnd, (HMENU)(ULONG_PTR)CTRL_ID_CUSTOM_COMBO, instance, NULL);
    if (custom_window_hwnd) {
        RECT client_rect = {0};
        GetClientRect(custom_window_hwnd, &client_rect);
        create_window_ok = g_custom_combo_created && (client_rect.bottom == 120);
        DestroyWindow(custom_window_hwnd);
    }

    __declspec(align(4)) BYTE template_buffer[128];
    memset(template_buffer, 0, sizeof template_buffer);
    BYTE *cursor = template_buffer;

    DLGTEMPLATE *dialog_header = (DLGTEMPLATE *)cursor;
    dialog_header->style = WS_CHILD | WS_VISIBLE;
    dialog_header->cdit = 1;
    dialog_header->cx = 80;
    dialog_header->cy = 40;
    cursor += sizeof(DLGTEMPLATE) + (3u * sizeof(WORD)); /* empty menu, class, title */
    append_dialog_item_class_name(template_buffer, cursor, WS_CHILD | WS_VISIBLE | CBS_DROPDOWN, 0,
                                  0, 60, 30, CTRL_ID_CUSTOM_DIALOG_ITEM, L"ComboBoxEx32");

    g_custom_combo_dialog_reply = 0;
    int dialog_template_ok = 0;

    HWND custom_dialog_hwnd = CreateDialogIndirectParamW(instance, (LPCDLGTEMPLATEW)template_buffer,
                                                         parent_hwnd, test_dialog_proc, 0);
    if (custom_dialog_hwnd) {
        LRESULT reply = SendDlgItemMessageW(custom_dialog_hwnd, CTRL_ID_CUSTOM_DIALOG_ITEM,
                                            WM_TEST_CUSTOM_CONTROL, 0, 0);
        dialog_template_ok = (reply == CUSTOM_CONTROL_REPLY && g_custom_combo_dialog_reply);
        DestroyWindow(custom_dialog_hwnd);
    }

    return create_window_ok && dialog_template_ok;
}

/* Check LISTBOX VK_DOWN scrolling and short-listbox selection highlight painting. */
static int check_listbox_scroll_and_short_paint(HINSTANCE instance, HWND parent_hwnd)
{
    int scroll_ok = 0;

    HWND scroll_listbox_hwnd =
        CreateWindowExW(0, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_BORDER, 0, 60, 120, 40,
                        parent_hwnd, (HMENU)(ULONG_PTR)CTRL_ID_SCROLL_LISTBOX, instance, NULL);
    if (scroll_listbox_hwnd) {
        for (int row = 0; row < SCROLL_LISTBOX_ITEMS; row++) {
            WCHAR item_label[16] = {L'R', L'o', L'w', (WCHAR)(L'0' + row), 0};
            SendMessageW(scroll_listbox_hwnd, LB_ADDSTRING, 0, (LPARAM)item_label);
        }

        SendMessageW(scroll_listbox_hwnd, LB_SETCURSEL, 0, 0);

        for (int step = 0; step < SCROLL_DOWN_STEPS; step++) {
            SendMessageW(scroll_listbox_hwnd, WM_KEYDOWN, VK_DOWN, 0);
        }

        LRESULT selected_index = SendMessageW(scroll_listbox_hwnd, LB_GETCURSEL, 0, 0);
        LRESULT top_index = SendMessageW(scroll_listbox_hwnd, LB_GETTOPINDEX, 0, 0);
        scroll_ok = (selected_index == SCROLL_DOWN_STEPS && top_index > 0);
        DestroyWindow(scroll_listbox_hwnd);
    }

    int short_paint_ok = 0;

    HWND short_listbox_hwnd = CreateWindowExW(
        0, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_BORDER, 10, 10, 120, SHORT_LISTBOX_HEIGHT,
        parent_hwnd, (HMENU)(ULONG_PTR)CTRL_ID_SHORT_LISTBOX, instance, NULL);
    if (short_listbox_hwnd) {
        SendMessageW(short_listbox_hwnd, LB_ADDSTRING, 0, (LPARAM)L"One");
        SendMessageW(short_listbox_hwnd, LB_ADDSTRING, 0, (LPARAM)L"Two");
        SendMessageW(short_listbox_hwnd, LB_SETCURSEL, 0, 0);
        InvalidateRect(short_listbox_hwnd, NULL, TRUE);
        SendMessageW(short_listbox_hwnd, WM_PAINT, 0, 0);

        HDC listbox_dc = GetDC(short_listbox_hwnd);
        if (listbox_dc) {
            COLORREF pixel_color = GetPixel(listbox_dc, 90, 6);
            short_paint_ok = (pixel_color == LISTBOX_HIGHLIGHT_COLOR);
            ReleaseDC(short_listbox_hwnd, listbox_dc);
        }

        DestroyWindow(short_listbox_hwnd);
    }

    return scroll_ok && short_paint_ok;
}

/* Check built-in EDIT subclassing (SetWindowLongW/CallWindowProcW) and
   SendMessageTimeoutW 4-byte result pointer marshaling. */
static int check_edit_subclass_and_timeout(HWND dialog_hwnd)
{
    HWND edit_hwnd = GetDlgItem(dialog_hwnd, CTRL_ID_DIALOG_EDIT);
    if (!edit_hwnd) {
        return 0;
    }

    g_original_edit_proc = (WNDPROC)(ULONG_PTR)SetWindowLongW(edit_hwnd, GWL_WNDPROC,
                                                              (LONG)(ULONG_PTR)edit_subclass_proc);
    SendMessageW(edit_hwnd, WM_SETTEXT, 0, (LPARAM)L"SubOK");

    WCHAR edit_text[32] = {0};
    SendMessageW(edit_hwnd, WM_GETTEXT, 32, (LPARAM)edit_text);

    struct {
        DWORD_PTR result;
        DWORD canary;
    } timeout_guard = {0, STACK_CANARY_TIMEOUT};

    LRESULT timeout_ok = SendMessageTimeoutW(edit_hwnd, WM_GETTEXTLENGTH, 0, 0, SMTO_NORMAL, 500,
                                             &timeout_guard.result);
    SetWindowLongW(edit_hwnd, GWL_WNDPROC, (LONG)(ULONG_PTR)g_original_edit_proc);

    int subclass_ok = g_subclass_saw_settext && wide_strings_equal_nocase(edit_text, L"SubOK");
    int result_ok = (timeout_ok != 0 && timeout_guard.result == EXPECTED_SUBCLASS_LEN &&
                     timeout_guard.canary == STACK_CANARY_TIMEOUT);
    return subclass_ok && result_ok;
}

/* Check ChildWindowFromPoint/Ex, IsDialogMessageW, WS_CHILD dialog visibility,
   wnd_extra slot 4, GetClassInfoW, Get/SetClassLongW, SysListView32 alias, and
   CheckMenuRadioItem. */
static int check_dialog_and_class_apis(HINSTANCE instance, HWND main_hwnd, HWND dialog_hwnd)
{
    HWND combo_hwnd = GetDlgItem(dialog_hwnd, CTRL_ID_DIALOG_COMBO_LIST);
    int child_point_ok = 0;

    if (combo_hwnd) {
        POINT probe_point = {20, 20};
        HWND direct_child = ChildWindowFromPoint(dialog_hwnd, probe_point);
        HWND filtered_child = ChildWindowFromPointEx(dialog_hwnd, probe_point, CWP_SKIPINVISIBLE);
        child_point_ok = (direct_child == combo_hwnd && filtered_child == combo_hwnd);
    }

    MSG null_hwnd_msg;
    memset(&null_hwnd_msg, 0, sizeof null_hwnd_msg);
    null_hwnd_msg.message = WM_USER;
    BOOL null_handled = IsDialogMessageW(dialog_hwnd, &null_hwnd_msg);

    MSG paint_msg;
    memset(&paint_msg, 0, sizeof paint_msg);
    paint_msg.hwnd = dialog_hwnd;
    paint_msg.message = WM_PAINT;
    BOOL paint_handled = IsDialogMessageW(dialog_hwnd, &paint_msg);

    __declspec(align(4)) BYTE child_template[64];
    memset(child_template, 0, sizeof child_template);
    DLGTEMPLATE *child_header = (DLGTEMPLATE *)child_template;
    child_header->style = WS_CHILD | WS_VISIBLE;
    child_header->cdit = 0;
    child_header->cx = 80;
    child_header->cy = 40;

    HWND child_dialog_hwnd = CreateDialogIndirectParamW(instance, (LPCDLGTEMPLATEW)child_template,
                                                        main_hwnd, test_dialog_proc, 0);
    int child_dialog_ok = 0;

    if (child_dialog_hwnd) {
        LONG child_style = GetWindowLongW(child_dialog_hwnd, GWL_STYLE);
        child_dialog_ok = ((child_style & WS_CAPTION) == 0) && IsWindowVisible(child_dialog_hwnd);
        DestroyWindow(child_dialog_hwnd);
    }

    SetWindowLongW(main_hwnd, WINDOW_EXTRA_SLOT0_OFFSET, WINDOW_EXTRA_VALUE_SLOT0);
    SetWindowLongW(main_hwnd, WINDOW_EXTRA_SLOT4_OFFSET, WINDOW_EXTRA_VALUE_SLOT4);
    int window_extra_ok =
        (GetWindowLongW(main_hwnd, WINDOW_EXTRA_SLOT0_OFFSET) == WINDOW_EXTRA_VALUE_SLOT0 &&
         GetWindowLongW(main_hwnd, WINDOW_EXTRA_SLOT4_OFFSET) == WINDOW_EXTRA_VALUE_SLOT4);

    WNDCLASSW queried_class;
    memset(&queried_class, 0, sizeof queried_class);
    BOOL class_info_ok = GetClassInfoW(instance, L"PetraWow64GuiClass", &queried_class) &&
                         queried_class.lpfnWndProc != NULL;

    DWORD original_class_style = GetClassLongW(main_hwnd, GCL_STYLE);
    SetClassLongW(main_hwnd, GCL_STYLE, (LONG)(original_class_style | CS_DBLCLKS));
    int class_long_ok = ((GetClassLongW(main_hwnd, GCL_STYLE) & CS_DBLCLKS) != 0);
    SetClassLongW(main_hwnd, GCL_STYLE, (LONG)original_class_style);

    HWND listview_hwnd =
        CreateWindowExW(0, L"SysListView32", L"", WS_CHILD | WS_VISIBLE, 0, 0, 40, 40, main_hwnd,
                        (HMENU)(ULONG_PTR)CTRL_ID_LISTVIEW_ALIAS, instance, NULL);
    int listview_alias_ok = 0;

    if (listview_hwnd) {
        WCHAR listview_class[32] = {0};
        GetClassNameW(listview_hwnd, listview_class, 32);
        listview_alias_ok = wide_strings_equal_nocase(listview_class, L"SysListView32");
        DestroyWindow(listview_hwnd);
    }

    SetLastError(0);
    BOOL menu_radio_result = CheckMenuRadioItem(NULL, 0, 1, 0, 0);
    int menu_radio_ok = (!menu_radio_result && GetLastError() == ERROR_INVALID_MENU_HANDLE);

    return child_point_ok && !null_handled && paint_handled && g_dialog_paint_seen &&
           child_dialog_ok && window_extra_ok && class_info_ok && class_long_ok &&
           listview_alias_ok && menu_radio_ok;
}

static int run_wow64_dialog_and_subclass_checks(HINSTANCE instance, HWND main_hwnd)
{
    __declspec(align(4)) BYTE template_buffer[320];
    memset(template_buffer, 0, sizeof template_buffer);
    BYTE *cursor = template_buffer;

    DLGTEMPLATE *dialog_header = (DLGTEMPLATE *)cursor;
    dialog_header->style = WS_POPUP | WS_CAPTION | WS_VISIBLE;
    dialog_header->cdit = 3;
    dialog_header->cx = 160;
    dialog_header->cy = 100;
    cursor += sizeof(DLGTEMPLATE) + (3u * sizeof(WORD)); /* empty menu, class, title */

    cursor = append_dialog_item_ordinal(template_buffer, cursor,
                                        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST, 8, 8, 120, 60,
                                        CTRL_ID_DIALOG_COMBO_LIST, DLG_CLASS_COMBOBOX);
    cursor = append_dialog_item_ordinal(template_buffer, cursor, WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                        8, 32, 120, 14, CTRL_ID_DIALOG_EDIT, DLG_CLASS_EDIT);
    append_dialog_item_ordinal(template_buffer, cursor, WS_CHILD | WS_VISIBLE | CBS_DROPDOWN, 8, 54,
                               120, 14, CTRL_ID_DIALOG_COMBO_EDIT, DLG_CLASS_COMBOBOX);

    HWND dialog_hwnd = CreateDialogIndirectParamW(instance, (LPCDLGTEMPLATEW)template_buffer, NULL,
                                                  test_dialog_proc, 0);
    if (!dialog_hwnd) {
        return 0;
    }

    SetWindowLongW(dialog_hwnd, DWLP_USER, DIALOG_USER_TEST_VALUE);
    LONG stored_dialog_user = GetWindowLongW(dialog_hwnd, DWLP_USER);
    LONG previous_dialog_proc =
        SetWindowLongW(dialog_hwnd, DWLP_DLGPROC, (LONG)(ULONG_PTR)hooked_dialog_proc);
    SendMessageW(dialog_hwnd, WM_TEST_DIALOG_HOOK, 0, 0);
    SetWindowLongW(dialog_hwnd, DWLP_DLGPROC, previous_dialog_proc);

    int dialog_long_ok = (stored_dialog_user == DIALOG_USER_TEST_VALUE) && g_dialog_hook_seen;
    int dialog_combos_ok = check_dialog_combo_controls(dialog_hwnd);
    int standalone_combos_ok = check_standalone_combo_boxes(instance, main_hwnd);
    int custom_class_ok = check_custom_registered_combo_class(instance, main_hwnd);
    int listboxes_ok = check_listbox_scroll_and_short_paint(instance, main_hwnd);
    int subclass_ok = check_edit_subclass_and_timeout(dialog_hwnd);
    int class_apis_ok = check_dialog_and_class_apis(instance, main_hwnd, dialog_hwnd);

    DestroyWindow(dialog_hwnd);
    return dialog_long_ok && dialog_combos_ok && standalone_combos_ok && custom_class_ok &&
           listboxes_ok && subclass_ok && class_apis_ok;
}

static int check_modal_message_box(HINSTANCE instance)
{
    struct {
        MSGBOXPARAMSW params;
        DWORD canary;
    } guard;
    memset(&guard, 0, sizeof guard);
    guard.params.cbSize = sizeof(MSGBOXPARAMSW);
    guard.params.hInstance = instance;
    guard.params.lpszText = L"WoW64 Modal MessageBoxIndirectW";
    guard.params.lpszCaption = L"WoW64 MsgBox";
    guard.params.dwStyle = MB_YESNO;
    guard.canary = STACK_CANARY_MSGBOX;

    int button_clicked = MessageBoxIndirectW(&guard.params);
    if (button_clicked != IDYES || guard.canary != STACK_CANARY_MSGBOX) {
        return EXIT_MODAL_MSGBOX_FAILED;
    }

    return EXIT_OK;
}

static int check_modal_open_file_dialog(BOOL(WINAPI *open_file_fn)(OpenFileName32W *))
{
    static const WCHAR k_title_file_path[] = L"C:\\w64title.bin";
    static const WCHAR k_title_text[] = L"WoW64 Open";

    HANDLE title_file = CreateFileW(k_title_file_path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (title_file == INVALID_HANDLE_VALUE) {
        return EXIT_MODAL_MAPPING_SETUP_FAILED;
    }

    DWORD bytes_written = 0;
    if (!WriteFile(title_file, k_title_text, (DWORD)sizeof k_title_text, &bytes_written, NULL) ||
        bytes_written != (DWORD)sizeof k_title_text) {
        CloseHandle(title_file);
        DeleteFileW(k_title_file_path);
        return EXIT_MODAL_MAPPING_SETUP_FAILED;
    }

    HANDLE file_mapping = CreateFileMappingW(title_file, NULL, PAGE_READONLY, 0, 0, NULL);

    LPVOID mapped_title_view =
        file_mapping ? MapViewOfFile(file_mapping, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!mapped_title_view) {
        if (file_mapping) {
            CloseHandle(file_mapping);
        }

        CloseHandle(title_file);
        DeleteFileW(k_title_file_path);
        return EXIT_MODAL_MAPPING_SETUP_FAILED;
    }

    WCHAR file_buffer[MAX_PATH] = L"C:\\readme.txt";
    WCHAR file_title_buffer[64] = {0};
    struct {
        OpenFileName32W dialog;
        DWORD canary;
    } guard;
    memset(&guard, 0, sizeof guard);
    guard.dialog.lStructSize = sizeof(OpenFileName32W);
    guard.dialog.lpstrFile = file_buffer;
    guard.dialog.nMaxFile = MAX_PATH;
    guard.dialog.lpstrFileTitle = file_title_buffer;
    guard.dialog.nMaxFileTitle = 64;
    guard.dialog.lpstrTitle = (LPCWSTR)mapped_title_view;
    guard.canary = STACK_CANARY_OPEN;

    BOOL accepted = open_file_fn(&guard.dialog);

    UnmapViewOfFile(mapped_title_view);
    CloseHandle(file_mapping);
    CloseHandle(title_file);
    DeleteFileW(k_title_file_path);

    if (!accepted || !wide_strings_equal_nocase(file_buffer, L"C:\\readme.txt") ||
        !wide_strings_equal_nocase(file_title_buffer, L"readme.txt") ||
        guard.dialog.nFilterIndex != 1u || guard.dialog.nFileOffset != EXPECTED_OPEN_FILE_OFFSET ||
        guard.dialog.nFileExtension != EXPECTED_OPEN_EXT_OFFSET ||
        guard.canary != STACK_CANARY_OPEN) {
        return EXIT_MODAL_OPEN_FAILED;
    }

    return EXIT_OK;
}

static int check_modal_save_file_dialog(BOOL(WINAPI *save_file_fn)(OpenFileName32W *))
{
    WCHAR file_buffer[MAX_PATH] = L"C:\\w64save";
    WCHAR file_title_buffer[64] = {0};
    struct {
        OpenFileName32W dialog;
        DWORD canary;
    } guard;
    memset(&guard, 0, sizeof guard);
    guard.dialog.lStructSize = sizeof(OpenFileName32W);
    guard.dialog.nFilterIndex = EXPECTED_SAVE_FILTER_IDX;
    guard.dialog.lpstrFile = file_buffer;
    guard.dialog.nMaxFile = MAX_PATH;
    guard.dialog.lpstrFileTitle = file_title_buffer;
    guard.dialog.nMaxFileTitle = 64;
    guard.dialog.lpstrTitle = L"WoW64 Save";
    guard.dialog.lpstrDefExt = L"txt";
    guard.canary = STACK_CANARY_SAVE;

    BOOL accepted = save_file_fn(&guard.dialog);
    if (!accepted || !wide_strings_equal_nocase(file_buffer, L"C:\\w64save.txt") ||
        !wide_strings_equal_nocase(file_title_buffer, L"w64save.txt") ||
        guard.dialog.nFilterIndex != EXPECTED_SAVE_FILTER_IDX ||
        guard.dialog.nFileOffset != EXPECTED_SAVE_FILE_OFFSET ||
        guard.dialog.nFileExtension != EXPECTED_SAVE_EXT_OFFSET ||
        guard.canary != STACK_CANARY_SAVE) {
        return EXIT_MODAL_SAVE_FAILED;
    }

    return EXIT_OK;
}

static int check_modal_browse_folder_dialog(void)
{
    typedef void *(WINAPI * BrowseForFolderFn)(BrowseInfo32W *);
    typedef BOOL(WINAPI * GetPathFromIdListFn)(const void *, LPWSTR);

    HMODULE shell_module = LoadLibraryA("shell32.dll");
    BrowseForFolderFn browse_folder_fn =
        shell_module ? (BrowseForFolderFn)GetProcAddress(shell_module, "SHBrowseForFolderW") : NULL;

    GetPathFromIdListFn pidl_to_path_fn =
        shell_module ? (GetPathFromIdListFn)GetProcAddress(shell_module, "SHGetPathFromIDListW")
                     : NULL;
    if (!browse_folder_fn || !pidl_to_path_fn) {
        if (shell_module) {
            FreeLibrary(shell_module);
        }

        return EXIT_MODAL_BROWSE_FAILED;
    }

    WCHAR display_name[MAX_PATH] = {0};
    WCHAR selected_path[MAX_PATH] = {0};
    struct {
        BrowseInfo32W info;
        DWORD canary;
    } guard;
    memset(&guard, 0, sizeof guard);
    guard.info.pszDisplayName = display_name;
    guard.info.lpszTitle = L"WoW64 Browse";
    guard.canary = STACK_CANARY_BROWSE;

    void *selected_pidl = browse_folder_fn(&guard.info);
    int browse_ok = (selected_pidl != NULL && guard.canary == STACK_CANARY_BROWSE &&
                     pidl_to_path_fn(selected_pidl, selected_path) && selected_path[0] == L'C' &&
                     selected_path[1] == L':');

    if (selected_pidl) {
        LocalFree(selected_pidl);
    }

    FreeLibrary(shell_module);
    return browse_ok ? EXIT_OK : EXIT_MODAL_BROWSE_FAILED;
}

/* Interactive modal dialog thunk test (driven by keyboard in desktop_checks.py). */
static int run_wow64_modal_dialogs(HINSTANCE instance)
{
    int status = check_modal_message_box(instance);
    if (status != EXIT_OK) {
        return status;
    }

    typedef BOOL(WINAPI * FileDialogFn)(OpenFileName32W *);
    HMODULE comdlg_module = LoadLibraryA("comdlg32.dll");
    FileDialogFn open_file_fn =
        comdlg_module ? (FileDialogFn)GetProcAddress(comdlg_module, "GetOpenFileNameW") : NULL;

    FileDialogFn save_file_fn =
        comdlg_module ? (FileDialogFn)GetProcAddress(comdlg_module, "GetSaveFileNameW") : NULL;
    if (!open_file_fn || !save_file_fn) {
        if (comdlg_module) {
            FreeLibrary(comdlg_module);
        }

        return EXIT_MODAL_OPEN_FAILED;
    }

    status = check_modal_open_file_dialog(open_file_fn);
    if (status == EXIT_OK) {
        status = check_modal_save_file_dialog(save_file_fn);
    }

    FreeLibrary(comdlg_module);

    if (status != EXIT_OK) {
        return status;
    }

    return check_modal_browse_folder_dialog();
}

static WORD g_accel_command_seen = 0;
typedef LRESULT(CALLBACK *w64_subclass_proc_function)(HWND, UINT, WPARAM, LPARAM, UINT_PTR,
                                                      DWORD_PTR);
typedef BOOL(WINAPI *w64_set_subclass_function)(HWND, w64_subclass_proc_function, UINT_PTR,
                                                DWORD_PTR);
typedef BOOL(WINAPI *w64_get_subclass_function)(HWND, w64_subclass_proc_function, UINT_PTR,
                                                DWORD_PTR *);
typedef BOOL(WINAPI *w64_remove_subclass_function)(HWND, w64_subclass_proc_function, UINT_PTR);
typedef LRESULT(WINAPI *w64_def_subclass_function)(HWND, UINT, WPARAM, LPARAM);
static w64_def_subclass_function g_w64_def_subclass = NULL;

static LRESULT CALLBACK wow64_subclass_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                            UINT_PTR subclass_id, DWORD_PTR ref_data)
{
    (void)subclass_id;

    if (message == WM_TEST_SUBCLASS_PING) {
        return g_w64_def_subclass(hwnd, message, wparam, lparam) + (LRESULT)ref_data;
    }

    return g_w64_def_subclass(hwnd, message, wparam, lparam);
}

static int check_wow64_accelerators(HWND main_hwnd)
{
    ACCEL entries[1];
    entries[0].fVirt = FVIRTKEY | FCONTROL;
    entries[0].key = 'S';
    entries[0].cmd = TEST_ACCEL_COMMAND_32;

    HACCEL accel = CreateAcceleratorTableW(entries, 1);
    if (!accel) {
        return 0;
    }

    BYTE key_state[TEST_KEY_STATE_BYTES];
    memset(key_state, 0, sizeof key_state);
    key_state[VK_CONTROL] = TEST_KEY_DOWN_MASK;
    SetKeyboardState(key_state);

    g_accel_command_seen = 0;
    MSG msg;
    memset(&msg, 0, sizeof msg);
    msg.hwnd = main_hwnd;
    msg.message = WM_KEYDOWN;
    msg.wParam = 'S';
    int translated = TranslateAcceleratorW(main_hwnd, accel, &msg) != 0 &&
                     g_accel_command_seen == TEST_ACCEL_COMMAND_32;

    memset(key_state, 0, sizeof key_state);
    SetKeyboardState(key_state);
    int destroyed = DestroyAcceleratorTable(accel) != 0;
    return translated && destroyed;
}

static int check_wow64_comctl_subclassing(HWND main_hwnd)
{
    HMODULE comctl_module = LoadLibraryA("comctl32.dll");
    if (!comctl_module) {
        return 0;
    }

    w64_set_subclass_function set_subclass = (w64_set_subclass_function)GetProcAddress(
        comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_SET_SUBCLASS));
    w64_get_subclass_function get_subclass = (w64_get_subclass_function)GetProcAddress(
        comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_GET_SUBCLASS));
    w64_remove_subclass_function remove_subclass = (w64_remove_subclass_function)GetProcAddress(
        comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_REMOVE_SUBCLASS));
    g_w64_def_subclass = (w64_def_subclass_function)GetProcAddress(
        comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_DEF_SUBCLASS));

    int ok = 0;

    if (set_subclass && get_subclass && remove_subclass && g_w64_def_subclass) {
        DWORD_PTR ref_out = 0;
        if (set_subclass(main_hwnd, wow64_subclass_proc, TEST_SUBCLASS_ID_32,
                         TEST_SUBCLASS_REF_32) &&
            get_subclass(main_hwnd, wow64_subclass_proc, TEST_SUBCLASS_ID_32, &ref_out) &&
            ref_out == TEST_SUBCLASS_REF_32) {
            LRESULT reply = SendMessageW(main_hwnd, WM_TEST_SUBCLASS_PING, 0, 0);
            ok = (reply == (LRESULT)(TEST_SUBCLASS_BASE_32 + TEST_SUBCLASS_REF_32)) &&
                 remove_subclass(main_hwnd, wow64_subclass_proc, TEST_SUBCLASS_ID_32);
        }
    }

    FreeLibrary(comctl_module);
    return ok;
}

static int check_nested_icon_info(void)
{
    ICONINFOEXW nested_info;
    memset(&nested_info, 0, sizeof nested_info);
    nested_info.cbSize = sizeof nested_info;
    HICON nested_stock = LoadIconW(NULL, MAKEINTRESOURCEW((ULONG_PTR)IDI_APPLICATION));
    int ok = nested_stock && GetIconInfoExW(nested_stock, &nested_info) &&
             nested_info.hbmColor != NULL && nested_info.hbmMask != NULL;
    delete_bitmap_pair(nested_info.hbmColor, nested_info.hbmMask);
    return ok;
}

static LRESULT CALLBACK main_window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_COMMAND: {
        g_accel_command_seen = LOWORD(wparam);
        return 0;
    }
    case WM_TEST_SUBCLASS_PING: {
        return TEST_SUBCLASS_BASE_32;
    }
    case WM_NCCREATE: {
        CREATESTRUCTW *create_info = (CREATESTRUCTW *)lparam;
        g_saw_nccreate = 1;

        if (create_info && create_info->lpCreateParams == MAGIC_CREATE_PARAM) {
            g_create_param_ok = 1;
        }

        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
    case WM_CREATE: {
        CREATESTRUCTW *create_info = (CREATESTRUCTW *)lparam;
        g_saw_create = 1;

        if (create_info && create_info->lpCreateParams != MAGIC_CREATE_PARAM) {
            g_create_param_ok = 0;
        }

        if (!check_nested_icon_info()) {
            g_create_param_ok = 0;
        }

        SetTimer(hwnd, PAINT_TIMER_ID, PAINT_TIMER_MS, NULL);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT paint_state;

        HDC device_context = BeginPaint(hwnd, &paint_state);
        if (device_context) {
            RECT client_rect;
            GetClientRect(hwnd, &client_rect);
            HBRUSH background_brush = CreateSolidBrush(RGB(28, 34, 46));
            FillRect(device_context, &client_rect, background_brush);
            DeleteObject(background_brush);
            SetBkMode(device_context, TRANSPARENT);
            SetTextColor(device_context, RGB(120, 230, 160));
            HFONT text_font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                                          0, 0, L"Inter");
            HGDIOBJ previous_font = text_font ? SelectObject(device_context, text_font) : NULL;
            const WCHAR banner_text[] = L"PetraOS WoW64 32-bit GUI OK";
            TextOutW(device_context, 24, 40, banner_text,
                     (int)(sizeof(banner_text) / sizeof(WCHAR) - 1));

            if (previous_font) {
                SelectObject(device_context, previous_font);
            }

            if (text_font) {
                DeleteObject(text_font);
            }

            g_saw_paint = 1;
            EndPaint(hwnd, &paint_state);
        }

        return 0;
    }
    case WM_TIMER:
        if (wparam == PAINT_TIMER_ID) {
            g_saw_timer = 1;
            KillTimer(hwnd, PAINT_TIMER_ID);
            DestroyWindow(hwnd);
        }

        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }

    return DefWindowProcW(hwnd, message, wparam, lparam);
}

enum {
    PE32_FILE_SIZE = 0x1000,
    PE32_HEADER_OFFSET = 0x80,
    PE32_RESOURCE_FILE_OFFSET = 0x400,
    PE32_RESOURCE_RVA = 0x1000,
    PE32_RESOURCE_SIZE = 0x800,
    PE32_IMAGE_SIZE = 0x2000,
    PE32_SECTION_ALIGNMENT = 0x1000,
    PE32_FILE_ALIGNMENT = 0x200,
    PE32_IMAGE_BASE = 0x10000000,
    PE32_OS_VERSION = 6,
    PE32_ROOT_ENTRIES = 2,
    PE32_ICON_ID = 1,
    PE32_ICON_SIDE = 4,
    PE32_ICON_BIT_COUNT = 32,
    PE32_MASK_STRIDE = 4,
    PE32_GROUP_TYPE = 1,
    PE32_DIRECTORY_ICON_OFFSET = 0x028,
    PE32_DIRECTORY_GROUP_OFFSET = 0x040,
    PE32_NAME_OFFSET = 0x058,
    PE32_LANGUAGE_ICON_OFFSET = 0x070,
    PE32_LANGUAGE_GROUP_OFFSET = 0x088,
    PE32_DATA_ICON_OFFSET = 0x0A0,
    PE32_DATA_GROUP_OFFSET = 0x0B0,
    PE32_PAYLOAD_ICON_OFFSET = 0x100,
    PE32_PAYLOAD_GROUP_OFFSET = 0x200,
    PE32_NAME_CHARS = 8,
};

static void init_wow64_resource_pe_headers(BYTE *image)
{
    IMAGE_DOS_HEADER *dos_header = (IMAGE_DOS_HEADER *)image;
    dos_header->e_magic = IMAGE_DOS_SIGNATURE;
    dos_header->e_lfanew = PE32_HEADER_OFFSET;

    IMAGE_NT_HEADERS32 *nt_headers = (IMAGE_NT_HEADERS32 *)(image + PE32_HEADER_OFFSET);
    nt_headers->Signature = IMAGE_NT_SIGNATURE;
    nt_headers->FileHeader.Machine = IMAGE_FILE_MACHINE_I386;
    nt_headers->FileHeader.NumberOfSections = 1;
    nt_headers->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER32);
    nt_headers->FileHeader.Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_DLL;

    IMAGE_OPTIONAL_HEADER32 *optional_header = &nt_headers->OptionalHeader;
    optional_header->Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    optional_header->ImageBase = PE32_IMAGE_BASE;
    optional_header->SectionAlignment = PE32_SECTION_ALIGNMENT;
    optional_header->FileAlignment = PE32_FILE_ALIGNMENT;
    optional_header->MajorOperatingSystemVersion = PE32_OS_VERSION;
    optional_header->MajorSubsystemVersion = PE32_OS_VERSION;
    optional_header->SizeOfImage = PE32_IMAGE_SIZE;
    optional_header->SizeOfHeaders = PE32_FILE_ALIGNMENT;
    optional_header->Subsystem = IMAGE_SUBSYSTEM_WINDOWS_GUI;
    optional_header->NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    optional_header->DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE].VirtualAddress =
        PE32_RESOURCE_RVA;
    optional_header->DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE].Size = PE32_RESOURCE_SIZE;

    static const char k_section_name[] = ".rsrc";
    IMAGE_SECTION_HEADER *section_header = IMAGE_FIRST_SECTION(nt_headers);
    memcpy(section_header->Name, k_section_name, sizeof(k_section_name) - 1);
    section_header->Misc.VirtualSize = PE32_RESOURCE_SIZE;
    section_header->VirtualAddress = PE32_RESOURCE_RVA;
    section_header->SizeOfRawData = PE32_RESOURCE_SIZE;
    section_header->PointerToRawData = PE32_RESOURCE_FILE_OFFSET;
    section_header->Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
}

static void init_wow64_resource_tree(BYTE *resource_base)
{
    DWORD language_en_us = MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);
    IMAGE_RESOURCE_DIRECTORY *root_directory = (IMAGE_RESOURCE_DIRECTORY *)resource_base;
    root_directory->NumberOfIdEntries = PE32_ROOT_ENTRIES;

    IMAGE_RESOURCE_DIRECTORY_ENTRY *root_entries =
        (IMAGE_RESOURCE_DIRECTORY_ENTRY *)(root_directory + 1);
    root_entries[0].Name = (DWORD)(ULONG_PTR)RT_ICON;
    root_entries[0].OffsetToData = IMAGE_RESOURCE_DATA_IS_DIRECTORY | PE32_DIRECTORY_ICON_OFFSET;
    root_entries[1].Name = (DWORD)(ULONG_PTR)RT_GROUP_ICON;
    root_entries[1].OffsetToData = IMAGE_RESOURCE_DATA_IS_DIRECTORY | PE32_DIRECTORY_GROUP_OFFSET;

    write_single_entry_resource_directory(resource_base, PE32_DIRECTORY_ICON_OFFSET, PE32_ICON_ID,
                                          IMAGE_RESOURCE_DATA_IS_DIRECTORY |
                                              PE32_LANGUAGE_ICON_OFFSET);

    static const WCHAR k_icon_name[] = L"MAINICON";
    IMAGE_RESOURCE_DIR_STRING_U *name_string =
        (IMAGE_RESOURCE_DIR_STRING_U *)(resource_base + PE32_NAME_OFFSET);
    name_string->Length = PE32_NAME_CHARS;
    memcpy(name_string->NameString, k_icon_name, PE32_NAME_CHARS * sizeof(WCHAR));

    IMAGE_RESOURCE_DIRECTORY *group_directory =
        (IMAGE_RESOURCE_DIRECTORY *)(resource_base + PE32_DIRECTORY_GROUP_OFFSET);
    group_directory->NumberOfNamedEntries = 1;
    IMAGE_RESOURCE_DIRECTORY_ENTRY *group_entry =
        (IMAGE_RESOURCE_DIRECTORY_ENTRY *)(group_directory + 1);
    group_entry->Name = IMAGE_RESOURCE_NAME_IS_STRING | PE32_NAME_OFFSET;
    group_entry->OffsetToData = IMAGE_RESOURCE_DATA_IS_DIRECTORY | PE32_LANGUAGE_GROUP_OFFSET;

    write_single_entry_resource_directory(resource_base, PE32_LANGUAGE_ICON_OFFSET, language_en_us,
                                          PE32_DATA_ICON_OFFSET);
    write_single_entry_resource_directory(resource_base, PE32_LANGUAGE_GROUP_OFFSET, language_en_us,
                                          PE32_DATA_GROUP_OFFSET);
}

static DWORD write_wow64_icon_payload(BYTE *resource_base)
{
    DWORD icon_size = sizeof(BITMAPINFOHEADER) + PE32_ICON_SIDE * PE32_ICON_SIDE * sizeof(DWORD) +
                      PE32_ICON_SIDE * PE32_MASK_STRIDE;
    IMAGE_RESOURCE_DATA_ENTRY *icon_data =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + PE32_DATA_ICON_OFFSET);
    icon_data->OffsetToData = PE32_RESOURCE_RVA + PE32_PAYLOAD_ICON_OFFSET;
    icon_data->Size = icon_size;

    BITMAPINFOHEADER *bitmap_header =
        (BITMAPINFOHEADER *)(resource_base + PE32_PAYLOAD_ICON_OFFSET);
    bitmap_header->biSize = sizeof(BITMAPINFOHEADER);
    bitmap_header->biWidth = PE32_ICON_SIDE;
    bitmap_header->biHeight = PE32_ICON_SIDE * TEST_ICON_DIB_HEIGHT_FACTOR;
    bitmap_header->biPlanes = 1;
    bitmap_header->biBitCount = PE32_ICON_BIT_COUNT;
    return icon_size;
}

static void write_wow64_group_icon_payload(BYTE *resource_base, DWORD icon_size)
{
    DWORD group_size = sizeof(TestGroupIconDirectory) + sizeof(TestGroupIconDirectoryEntry);
    IMAGE_RESOURCE_DATA_ENTRY *group_data =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + PE32_DATA_GROUP_OFFSET);
    group_data->OffsetToData = PE32_RESOURCE_RVA + PE32_PAYLOAD_GROUP_OFFSET;
    group_data->Size = group_size;

    TestGroupIconDirectory *group_header =
        (TestGroupIconDirectory *)(resource_base + PE32_PAYLOAD_GROUP_OFFSET);
    group_header->type = PE32_GROUP_TYPE;
    group_header->count = 1;

    TestGroupIconDirectoryEntry *group_payload_entry =
        (TestGroupIconDirectoryEntry *)(group_header + 1);
    group_payload_entry->width = PE32_ICON_SIDE;
    group_payload_entry->height = PE32_ICON_SIDE;
    group_payload_entry->planes = 1;
    group_payload_entry->bit_count = PE32_ICON_BIT_COUNT;
    group_payload_entry->resource_bytes = icon_size;
    group_payload_entry->icon_id = PE32_ICON_ID;
}

static int write_wow64_named_icon_dll(const WCHAR *path)
{
    BYTE image[PE32_FILE_SIZE];
    memset(image, 0, sizeof image);

    init_wow64_resource_pe_headers(image);

    BYTE *resource_base = image + PE32_RESOURCE_FILE_OFFSET;
    init_wow64_resource_tree(resource_base);
    DWORD icon_size = write_wow64_icon_payload(resource_base);
    write_wow64_group_icon_payload(resource_base, icon_size);

    HANDLE file =
        CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    if (file == INVALID_HANDLE_VALUE) {
        return 0;
    }

    DWORD written = 0;
    int ok = WriteFile(file, image, sizeof image, &written, NULL) && written == sizeof image;
    CloseHandle(file);
    return ok;
}

static int check_wow64_named_icon_info_ex(void)
{
    const WCHAR *dll_path = L"C:\\rsrc32_test.dll";

    if (!write_wow64_named_icon_dll(dll_path)) {
        return 0;
    }

    HMODULE module = LoadLibraryW(dll_path);

    if (!module) {
        DeleteFileW(dll_path);
        return 0;
    }

    HICON named_icon = LoadIconW(module, L"MAINICON");
    ICONINFOEXW info_w;
    memset(&info_w, 0, sizeof info_w);
    info_w.cbSize = sizeof info_w;
    int wide_ok = named_icon && GetIconInfoExW(named_icon, &info_w) &&
                  wide_strings_equal_nocase(info_w.szResName, L"MAINICON") &&
                  info_w.szModName[0] != L'\0';
    delete_bitmap_pair(info_w.hbmColor, info_w.hbmMask);

    ICONINFOEXA info_a;
    memset(&info_a, 0, sizeof info_a);
    info_a.cbSize = sizeof info_a;
    int narrow_ok = named_icon && GetIconInfoExA(named_icon, &info_a) &&
                    string_contains(info_a.szResName, "MAINICON") && info_a.szModName[0] != '\0';
    delete_bitmap_pair(info_a.hbmColor, info_a.hbmMask);

    FreeLibrary(module);
    DeleteFileW(dll_path);
    return wide_ok && narrow_ok;
}

static int check_wow64_icons(void)
{
    enum {
        WOW64_ICON_SIDE = 4,
        WOW64_ICON_PIXELS = 16,
        WOW64_CANVAS_SIDE = 8,
        WOW64_RIGHT_HALF_MASK = 0x30,
        WOW64_COLOR_BPP = 32,
        WOW64_MASK_BPP = 1,
        WOW64_RED_PIXEL = 0x00FF0000u,
        WOW64_BLACK_PIXEL = 0x00000000u,
    };

    DWORD color_bits[WOW64_ICON_PIXELS];
    WORD mask_bits[WOW64_ICON_SIDE];

    for (int i = 0; i < WOW64_ICON_PIXELS; i++) {
        color_bits[i] =
            (i % WOW64_ICON_SIDE < WOW64_ICON_SIDE / 2) ? WOW64_RED_PIXEL : WOW64_BLACK_PIXEL;
    }

    for (int y = 0; y < WOW64_ICON_SIDE; y++) {
        mask_bits[y] = WOW64_RIGHT_HALF_MASK;
    }

    HBITMAP color_bitmap =
        CreateBitmap(WOW64_ICON_SIDE, WOW64_ICON_SIDE, 1, WOW64_COLOR_BPP, color_bits);
    HBITMAP mask_bitmap =
        CreateBitmap(WOW64_ICON_SIDE, WOW64_ICON_SIDE, 1, WOW64_MASK_BPP, mask_bits);

    if (!color_bitmap || !mask_bitmap) {
        return 0;
    }

    ICONINFO icon_info;
    memset(&icon_info, 0, sizeof icon_info);
    icon_info.fIcon = TRUE;
    icon_info.hbmMask = mask_bitmap;
    icon_info.hbmColor = color_bitmap;
    HICON icon = CreateIconIndirect(&icon_info);
    DeleteObject(color_bitmap);
    DeleteObject(mask_bitmap);

    if (!icon) {
        return 0;
    }

    ICONINFO queried;
    memset(&queried, 0, sizeof queried);
    int icon_ok =
        GetIconInfo(icon, &queried) && queried.fIcon && queried.hbmColor && queried.hbmMask;
    delete_bitmap_pair(queried.hbmColor, queried.hbmMask);

    ICONINFOEXW queried_ex;
    memset(&queried_ex, 0, sizeof queried_ex);
    queried_ex.cbSize = sizeof queried_ex;
    int icon_ex_ok = GetIconInfoExW(icon, &queried_ex) && queried_ex.fIcon && queried_ex.hbmColor &&
                     queried_ex.hbmMask;
    delete_bitmap_pair(queried_ex.hbmColor, queried_ex.hbmMask);

    HICON raw_icon = CreateIcon(NULL, WOW64_ICON_SIDE, WOW64_ICON_SIDE, 1, WOW64_COLOR_BPP,
                                (const BYTE *)mask_bits, (const BYTE *)color_bits);
    int raw_icon_ok = raw_icon != NULL && DestroyIcon(raw_icon) != 0;

    HDC mem_dc = CreateCompatibleDC(NULL);
    HBITMAP canvas =
        mem_dc ? CreateCompatibleBitmap(mem_dc, WOW64_CANVAS_SIDE, WOW64_CANVAS_SIDE) : NULL;
    int draw_ok = 0;

    if (mem_dc && canvas) {
        HGDIOBJ previous = SelectObject(mem_dc, canvas);
        HBRUSH background = CreateSolidBrush(RGB(0, 0, 255));
        RECT canvas_rect = {0, 0, WOW64_CANVAS_SIDE, WOW64_CANVAS_SIDE};
        FillRect(mem_dc, &canvas_rect, background);
        DeleteObject(background);
        draw_ok =
            DrawIconEx(mem_dc, 0, 0, icon, WOW64_ICON_SIDE, WOW64_ICON_SIDE, 0, NULL, DI_NORMAL) &&
            GetPixel(mem_dc, 0, 0) == RGB(255, 0, 0) &&
            GetPixel(mem_dc, WOW64_ICON_SIDE - 1, 0) == RGB(0, 0, 255);
        SelectObject(mem_dc, previous);
    }

    if (canvas) {
        DeleteObject(canvas);
    }

    if (mem_dc) {
        DeleteDC(mem_dc);
    }

    return icon_ok && icon_ex_ok && raw_icon_ok && draw_ok && DestroyIcon(icon) &&
           !DestroyIcon(icon) && check_wow64_named_icon_info_ex();
}

static int check_wow64_mouse_tracking(HWND parent_hwnd)
{
    TRACKMOUSEEVENT track_request;
    memset(&track_request, 0, sizeof track_request);
    track_request.cbSize = sizeof track_request;
    track_request.dwFlags = TME_LEAVE;
    track_request.hwndTrack = parent_hwnd;

    if (!TrackMouseEvent(&track_request)) {
        return 0;
    }

    track_request.dwFlags = TME_CANCEL | TME_LEAVE;
    return TrackMouseEvent(&track_request) != 0;
}

static int check_wow64_caret_and_scrollbars(HINSTANCE instance, HWND parent_hwnd)
{
    enum {
        WOW64_CARET_WIDTH = 2,
        WOW64_CARET_HEIGHT = 10,
        WOW64_CARET_X = 12,
        WOW64_CARET_Y = 14,
        WOW64_CHILD_ID = 310,
        WOW64_CHILD_WIDTH = 100,
        WOW64_CHILD_HEIGHT = 60,
        WOW64_SCROLLBAR_WIDTH = 16,
    };

    POINT caret_point = {-1, -1};
    int caret_ok = CreateCaret(parent_hwnd, NULL, WOW64_CARET_WIDTH, WOW64_CARET_HEIGHT) &&
                   SetCaretPos(WOW64_CARET_X, WOW64_CARET_Y) && GetCaretPos(&caret_point) &&
                   caret_point.x == WOW64_CARET_X && caret_point.y == WOW64_CARET_Y &&
                   DestroyCaret();

    WNDCLASSEXW child_class;
    memset(&child_class, 0, sizeof child_class);
    child_class.cbSize = sizeof child_class;
    child_class.lpfnWndProc = DefWindowProcW;
    child_class.hInstance = instance;
    child_class.lpszClassName = L"PetraWow64ScrollChild";
    RegisterClassExW(&child_class);

    HWND child = CreateWindowExW(
        0, child_class.lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL, 0, 0,
        WOW64_CHILD_WIDTH, WOW64_CHILD_HEIGHT, parent_hwnd, (HMENU)WOW64_CHILD_ID, instance, NULL);
    RECT client_rect = {0, 0, 0, 0};

    if (child) {
        GetClientRect(child, &client_rect);
        DestroyWindow(child);
    }

    return caret_ok && child != NULL &&
           client_rect.right == WOW64_CHILD_WIDTH - WOW64_SCROLLBAR_WIDTH &&
           client_rect.bottom == WOW64_CHILD_HEIGHT;
}

static int check_wow64_menus(HWND parent_hwnd)
{
    enum {
        WOW64_MENU_COMMAND_FIRST = 5101,
        WOW64_MENU_COMMAND_SECOND = 5102,
        WOW64_MENU_ITEM_DATA = 0xCAFEBABEu,
        WOW64_MENU_HELP_ID = 321,
        WOW64_MENU_TEXT_CAPACITY = 32,
        WOW64_MENU_BAR_HEIGHT = 22,
    };

    HMENU bar = CreateMenu();
    HMENU popup = CreatePopupMenu();

    if (!bar || !popup) {
        return 0;
    }

    MENUITEMINFOW insert_info;
    memset(&insert_info, 0, sizeof insert_info);
    insert_info.cbSize = sizeof insert_info;
    insert_info.fMask = MIIM_ID | MIIM_STRING | MIIM_DATA;
    insert_info.wID = WOW64_MENU_COMMAND_FIRST;
    insert_info.dwItemData = WOW64_MENU_ITEM_DATA;
    insert_info.dwTypeData = (LPWSTR)L"&First";

    int crud_ok = InsertMenuItemW(popup, 0, TRUE, &insert_info) &&
                  AppendMenuA(popup, MF_STRING, WOW64_MENU_COMMAND_SECOND, "&Second") &&
                  AppendMenuW(bar, MF_POPUP, (UINT_PTR)popup, L"&Menu") &&
                  GetMenuItemCount(bar) == 1 && GetSubMenu(bar, 0) == popup &&
                  CheckMenuRadioItem(bar, WOW64_MENU_COMMAND_FIRST, WOW64_MENU_COMMAND_SECOND,
                                     WOW64_MENU_COMMAND_FIRST, MF_BYCOMMAND) &&
                  CheckMenuRadioItem(bar, WOW64_MENU_COMMAND_FIRST, WOW64_MENU_COMMAND_SECOND,
                                     WOW64_MENU_COMMAND_SECOND, MF_BYCOMMAND);

    WCHAR text_buf[WOW64_MENU_TEXT_CAPACITY] = {0};
    MENUITEMINFOW read_item;
    memset(&read_item, 0, sizeof read_item);
    read_item.cbSize = sizeof read_item;
    read_item.fMask = MIIM_ID | MIIM_STRING | MIIM_DATA | MIIM_FTYPE;
    read_item.dwTypeData = text_buf;
    read_item.cch = ARRAYSIZE(text_buf);
    int item_info_ok =
        GetMenuItemInfoW(popup, 0, TRUE, &read_item) && read_item.wID == WOW64_MENU_COMMAND_FIRST &&
        read_item.dwItemData == WOW64_MENU_ITEM_DATA && (read_item.fType & MFT_RADIOCHECK) == 0 &&
        wide_strings_equal_nocase(text_buf, L"&First");

    MENUINFO set_info;
    memset(&set_info, 0, sizeof set_info);
    set_info.cbSize = sizeof set_info;
    set_info.fMask = MIM_HELPID | MIM_MENUDATA;
    set_info.dwContextHelpID = WOW64_MENU_HELP_ID;
    set_info.dwMenuData = WOW64_MENU_ITEM_DATA;
    MENUINFO get_info;
    memset(&get_info, 0, sizeof get_info);
    get_info.cbSize = sizeof get_info;
    get_info.fMask = MIM_HELPID | MIM_MENUDATA;
    int menu_info_ok = SetMenuInfo(bar, &set_info) && GetMenuInfo(bar, &get_info) &&
                       get_info.dwContextHelpID == WOW64_MENU_HELP_ID &&
                       get_info.dwMenuData == WOW64_MENU_ITEM_DATA;

    int bar_info_ok = 0;

    if (SetMenu(parent_hwnd, bar) && GetMenu(parent_hwnd) == bar) {
        MENUBARINFO bar_info;
        memset(&bar_info, 0, sizeof bar_info);
        bar_info.cbSize = sizeof bar_info;
        bar_info_ok = GetMenuBarInfo(parent_hwnd, OBJID_MENU, 0, &bar_info) &&
                      bar_info.hMenu == bar &&
                      (bar_info.rcBar.bottom - bar_info.rcBar.top) == WOW64_MENU_BAR_HEIGHT;
        SetMenu(parent_hwnd, NULL);
    }

    int destroy_ok = DestroyMenu(bar) && GetMenuItemCount(popup) == -1;
    return crud_ok && item_info_ok && menu_info_ok && bar_info_ok && destroy_ok;
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous_instance, LPSTR command_line,
                   int show_command)
{
    (void)previous_instance;

    if (command_line) {
        const char *arg = command_line;
        while (*arg == ' ' || *arg == '\t') {
            arg++;
        }

        if (string_contains(arg, "--modal") && arg[0] == '-') {
            return run_wow64_modal_dialogs(instance);
        }
    }

    WNDCLASSEXW window_class;
    memset(&window_class, 0, sizeof window_class);
    window_class.cbSize = sizeof window_class;
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = main_window_proc;
    window_class.cbWndExtra = WINDOW_EXTRA_BYTES;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    window_class.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    window_class.lpszClassName = L"PetraWow64GuiClass";

    if (!RegisterClassExW(&window_class)) {
        return EXIT_REGISTER_CLASS_FAILED;
    }

    HWND main_hwnd = CreateWindowExW(0, window_class.lpszClassName, L"WoW64 32-bit GUI Test",
                                     WS_OVERLAPPEDWINDOW, 120, 120, 380, 180, NULL, NULL, instance,
                                     MAGIC_CREATE_PARAM);
    if (!main_hwnd) {
        return EXIT_CREATE_WINDOW_FAILED;
    }

    ShowWindow(main_hwnd, show_command ? show_command : SW_SHOW);
    UpdateWindow(main_hwnd);

    SendMessageW(main_hwnd, WM_SETTEXT, 0, (LPARAM)L"WoW64TitleOK");
    WCHAR title_buffer[64] = {0};

    LRESULT title_length = SendMessageW(main_hwnd, WM_GETTEXT, 64, (LPARAM)title_buffer);
    if (title_length == EXPECTED_TITLE_LENGTH &&
        wide_strings_equal_nocase(title_buffer, L"WoW64TitleOK")) {
        g_window_text_ok = 1;
    }

    g_dialog_checks_ok =
        run_wow64_dialog_and_subclass_checks(instance, main_hwnd) &&
        check_wow64_accelerators(main_hwnd) && check_wow64_comctl_subclassing(main_hwnd) &&
        check_wow64_icons() && check_wow64_mouse_tracking(main_hwnd) &&
        check_wow64_caret_and_scrollbars(instance, main_hwnd) && check_wow64_menus(main_hwnd);

    MSG message;
    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    int all_passed = g_saw_nccreate && g_saw_create && g_create_param_ok && g_saw_paint &&
                     g_saw_timer && g_window_text_ok && g_dialog_checks_ok;

    HANDLE output_file = CreateFileA("C:\\wow64gui.out", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL, NULL);
    if (output_file != INVALID_HANDLE_VALUE) {
        const char *result_line = all_passed ? "WOW64GUI PASS\n" : "WOW64GUI FAIL\n";
        DWORD bytes_written = 0;
        WriteFile(output_file, result_line, 14, &bytes_written, NULL);
        CloseHandle(output_file);
    }

    if (!all_passed) {
        if (!g_saw_nccreate) {
            return EXIT_MISSING_NCCREATE;
        }

        if (!g_saw_create) {
            return EXIT_MISSING_CREATE;
        }

        if (!g_create_param_ok) {
            return EXIT_BAD_CREATE_PARAM;
        }

        if (!g_saw_paint) {
            return EXIT_MISSING_PAINT;
        }

        if (!g_saw_timer) {
            return EXIT_MISSING_TIMER;
        }

        return EXIT_DIALOG_OR_TEXT_CHECK_FAILED;
    }

    return EXIT_OK;
}

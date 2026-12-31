/* ntdll_subclass.c -- Ring-3 comctl32.dll window subclassing (#410..#413):
 * SetWindowSubclass, GetWindowSubclass, RemoveWindowSubclass, DefSubclassProc.
 *
 * Compiled into both 64-bit ntdll.dll and 32-bit SysWOW64/ntdll.dll with zero CRT
 * dependencies. Stores the per-window subclass chain in a heap block referenced
 * by a window property on the HWND, and resolves user32.dll functions lazily so
 * ntdll.dll does not take a load-time import dependency on user32.dll.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#pragma warning(disable : 4273)

HLOCAL WINAPI LocalAlloc(UINT uFlags, SIZE_T uBytes);
HLOCAL WINAPI LocalFree(HLOCAL hMem);
DWORD WINAPI GetCurrentProcessId(VOID);
DWORD WINAPI GetCurrentThreadId(VOID);

typedef LRESULT(CALLBACK *PetraSubclassProc)(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                             UINT_PTR subclass_id, DWORD_PTR ref_data);

typedef BOOL(WINAPI *is_window_function)(HWND hwnd);
typedef DWORD(WINAPI *get_window_thread_process_id_function)(HWND hwnd, LPDWORD process_id_out);
typedef HANDLE(WINAPI *get_prop_w_function)(HWND hwnd, LPCWSTR name);
typedef BOOL(WINAPI *set_prop_w_function)(HWND hwnd, LPCWSTR name, HANDLE data);
typedef HANDLE(WINAPI *remove_prop_w_function)(HWND hwnd, LPCWSTR name);
typedef LONG_PTR(WINAPI *get_window_long_function)(HWND hwnd, int index);
typedef LONG_PTR(WINAPI *set_window_long_function)(HWND hwnd, int index, LONG_PTR new_value);
typedef LRESULT(WINAPI *call_window_proc_w_function)(WNDPROC previous_proc, HWND hwnd, UINT message,
                                                     WPARAM wparam, LPARAM lparam);
typedef LRESULT(WINAPI *def_window_proc_w_function)(HWND hwnd, UINT message, WPARAM wparam,
                                                    LPARAM lparam);

typedef struct SubclassUser32Api {
    LONG initialized;
    int ready;
    is_window_function is_window;
    get_window_thread_process_id_function get_window_thread_process_id;
    get_prop_w_function get_prop_w;
    set_prop_w_function set_prop_w;
    remove_prop_w_function remove_prop_w;
    get_window_long_function get_window_long_w;
    set_window_long_function set_window_long_w;
    call_window_proc_w_function call_window_proc_w;
    def_window_proc_w_function def_window_proc_w;
} SubclassUser32Api;

typedef struct SubclassEntry {
    PetraSubclassProc proc;
    UINT_PTR subclass_id;
    DWORD_PTR ref_data;
} SubclassEntry;

typedef struct SubclassCallFrame {
    struct SubclassCallFrame *previous;
    UINT next_index;
} SubclassCallFrame;

typedef struct SubclassHeader {
    WNDPROC original_window_proc;
    UINT count;
    UINT capacity;
    int destroying;
    SubclassCallFrame *active_frame;
    SubclassEntry *entries;
} SubclassHeader;

enum {
    SUBCLASS_INITIAL_CAPACITY = 4u,
};

static const WCHAR SUBCLASS_PROP_NAME[] = L"PetraComctlSubclass";
static SubclassUser32Api g_subclass_api;

static int subclass_ensure_api(void)
{
    if (g_subclass_api.initialized) {
        return g_subclass_api.ready;
    }

    HMODULE user32_module = GetModuleHandleA("user32.dll");
    if (!user32_module) {
        user32_module = LoadLibraryA("user32.dll");
    }

    if (!user32_module) {
        return 0;
    }

#ifdef _WIN64
    const char *get_long_name = "GetWindowLongPtrW";
    const char *set_long_name = "SetWindowLongPtrW";
#else
    const char *get_long_name = "GetWindowLongW";
    const char *set_long_name = "SetWindowLongW";
#endif

    g_subclass_api.is_window = (is_window_function)GetProcAddress(user32_module, "IsWindow");
    g_subclass_api.get_window_thread_process_id =
        (get_window_thread_process_id_function)GetProcAddress(user32_module,
                                                              "GetWindowThreadProcessId");
    g_subclass_api.get_prop_w = (get_prop_w_function)GetProcAddress(user32_module, "GetPropW");
    g_subclass_api.set_prop_w = (set_prop_w_function)GetProcAddress(user32_module, "SetPropW");
    g_subclass_api.remove_prop_w =
        (remove_prop_w_function)GetProcAddress(user32_module, "RemovePropW");
    g_subclass_api.get_window_long_w =
        (get_window_long_function)GetProcAddress(user32_module, get_long_name);
    g_subclass_api.set_window_long_w =
        (set_window_long_function)GetProcAddress(user32_module, set_long_name);
    g_subclass_api.call_window_proc_w =
        (call_window_proc_w_function)GetProcAddress(user32_module, "CallWindowProcW");
    g_subclass_api.def_window_proc_w =
        (def_window_proc_w_function)GetProcAddress(user32_module, "DefWindowProcW");
    g_subclass_api.ready =
        g_subclass_api.is_window && g_subclass_api.get_window_thread_process_id &&
        g_subclass_api.get_prop_w && g_subclass_api.set_prop_w && g_subclass_api.remove_prop_w &&
        g_subclass_api.get_window_long_w && g_subclass_api.set_window_long_w &&
        g_subclass_api.call_window_proc_w && g_subclass_api.def_window_proc_w;
    g_subclass_api.initialized = 1;
    return g_subclass_api.ready;
}

static int subclass_is_own_thread_window(HWND hwnd)
{
    if (!g_subclass_api.is_window(hwnd)) {
        return 0;
    }

    DWORD process_id = 0;
    DWORD thread_id = g_subclass_api.get_window_thread_process_id(hwnd, &process_id);
    return thread_id != 0u && process_id == GetCurrentProcessId() &&
           thread_id == GetCurrentThreadId();
}

static SubclassHeader *subclass_get_header(HWND hwnd)
{
    return (SubclassHeader *)g_subclass_api.get_prop_w(hwnd, SUBCLASS_PROP_NAME);
}

static void subclass_free_header(SubclassHeader *header)
{
    if (!header) {
        return;
    }

    if (header->entries) {
        LocalFree(header->entries);
    }

    LocalFree(header);
}

static LRESULT CALLBACK subclass_master_window_proc(HWND hwnd, UINT message, WPARAM wparam,
                                                    LPARAM lparam);

static void subclass_detach_if_empty(HWND hwnd, SubclassHeader *header)
{
    if (!header || header->active_frame != NULL) {
        return;
    }

    if (header->count > 0u && !header->destroying) {
        return;
    }

    LONG_PTR current_proc = g_subclass_api.get_window_long_w(hwnd, GWLP_WNDPROC);
    if (current_proc == (LONG_PTR)subclass_master_window_proc) {
        if (header->original_window_proc) {
            g_subclass_api.set_window_long_w(hwnd, GWLP_WNDPROC,
                                             (LONG_PTR)header->original_window_proc);
        }
    } else if (!header->destroying) {
        /* Another window procedure sits above subclass_master_window_proc and
           still chains through us; keep the header alive until we are top of
           the chain again or WM_NCDESTROY arrives. */
        return;
    }

    g_subclass_api.remove_prop_w(hwnd, SUBCLASS_PROP_NAME);
    subclass_free_header(header);
}

static LRESULT subclass_invoke_next(SubclassHeader *header, HWND hwnd, UINT message, WPARAM wparam,
                                    LPARAM lparam)
{
    SubclassCallFrame *frame = header->active_frame;

    if (frame && frame->next_index > 0u) {
        frame->next_index--;
        SubclassEntry entry = header->entries[frame->next_index];
        return entry.proc(hwnd, message, wparam, lparam, entry.subclass_id, entry.ref_data);
    }

    if (header->original_window_proc) {
        return g_subclass_api.call_window_proc_w(header->original_window_proc, hwnd, message,
                                                 wparam, lparam);
    }

    return g_subclass_api.def_window_proc_w(hwnd, message, wparam, lparam);
}

static LRESULT CALLBACK subclass_master_window_proc(HWND hwnd, UINT message, WPARAM wparam,
                                                    LPARAM lparam)
{
    if (!subclass_ensure_api()) {
        return 0;
    }

    if (!subclass_is_own_thread_window(hwnd)) {
        return g_subclass_api.def_window_proc_w(hwnd, message, wparam, lparam);
    }

    SubclassHeader *header = subclass_get_header(hwnd);
    if (!header) {
        return g_subclass_api.def_window_proc_w(hwnd, message, wparam, lparam);
    }

    SubclassCallFrame frame;
    frame.previous = header->active_frame;
    frame.next_index = header->count;
    header->active_frame = &frame;

    if (message == WM_NCDESTROY) {
        header->destroying = 1;
    }

    LRESULT result = subclass_invoke_next(header, hwnd, message, wparam, lparam);
    header->active_frame = frame.previous;
    subclass_detach_if_empty(hwnd, header);
    return result;
}

static int subclass_find_entry(const SubclassHeader *header, PetraSubclassProc proc,
                               UINT_PTR subclass_id, UINT *index_out)
{
    for (UINT i = 0; i < header->count; i++) {
        if (header->entries[i].proc == proc && header->entries[i].subclass_id == subclass_id) {
            *index_out = i;
            return 1;
        }
    }

    return 0;
}

static int subclass_grow_entries(SubclassHeader *header)
{
    UINT new_capacity =
        header->capacity ? (header->capacity * 2u) : (UINT)SUBCLASS_INITIAL_CAPACITY;
    SubclassEntry *new_entries =
        (SubclassEntry *)LocalAlloc(LPTR, (SIZE_T)new_capacity * sizeof(SubclassEntry));

    if (!new_entries) {
        return 0;
    }

    for (UINT i = 0; i < header->count; i++) {
        new_entries[i] = header->entries[i];
    }

    if (header->entries) {
        LocalFree(header->entries);
    }

    header->entries = new_entries;
    header->capacity = new_capacity;
    return 1;
}

static int subclass_install_header(HWND hwnd, SubclassHeader *header)
{
    LONG_PTR previous_proc = g_subclass_api.get_window_long_w(hwnd, GWLP_WNDPROC);
    if (!previous_proc) {
        return 0;
    }

    header->original_window_proc = (WNDPROC)previous_proc;

    if (!g_subclass_api.set_prop_w(hwnd, SUBCLASS_PROP_NAME, (HANDLE)header)) {
        return 0;
    }

    g_subclass_api.set_window_long_w(hwnd, GWLP_WNDPROC, (LONG_PTR)subclass_master_window_proc);
    return 1;
}

BOOL WINAPI SetWindowSubclass(HWND hwnd, PetraSubclassProc proc, UINT_PTR subclass_id,
                              DWORD_PTR ref_data)
{
    if (!proc || !subclass_ensure_api() || !subclass_is_own_thread_window(hwnd)) {
        return FALSE;
    }

    SubclassHeader *header = subclass_get_header(hwnd);
    int created_header = 0;

    if (!header) {
        header = (SubclassHeader *)LocalAlloc(LPTR, sizeof(SubclassHeader));
        if (!header) {
            return FALSE;
        }

        created_header = 1;
    }

    UINT existing_index = 0;

    if (subclass_find_entry(header, proc, subclass_id, &existing_index)) {
        header->entries[existing_index].ref_data = ref_data;
        return TRUE;
    }

    if (header->count >= header->capacity && !subclass_grow_entries(header)) {
        if (created_header) {
            subclass_free_header(header);
        }

        return FALSE;
    }

    if (created_header && !subclass_install_header(hwnd, header)) {
        subclass_free_header(header);
        return FALSE;
    }

    header->entries[header->count].proc = proc;
    header->entries[header->count].subclass_id = subclass_id;
    header->entries[header->count].ref_data = ref_data;
    header->count++;
    return TRUE;
}

BOOL WINAPI GetWindowSubclass(HWND hwnd, PetraSubclassProc proc, UINT_PTR subclass_id,
                              DWORD_PTR *ref_data_out)
{
    if (!proc || !subclass_ensure_api() || !subclass_is_own_thread_window(hwnd)) {
        return FALSE;
    }

    SubclassHeader *header = subclass_get_header(hwnd);
    if (!header) {
        return FALSE;
    }

    UINT existing_index = 0;

    if (!subclass_find_entry(header, proc, subclass_id, &existing_index)) {
        return FALSE;
    }

    if (ref_data_out) {
        *ref_data_out = header->entries[existing_index].ref_data;
    }

    return TRUE;
}

BOOL WINAPI RemoveWindowSubclass(HWND hwnd, PetraSubclassProc proc, UINT_PTR subclass_id)
{
    if (!proc || !subclass_ensure_api() || !subclass_is_own_thread_window(hwnd)) {
        return FALSE;
    }

    SubclassHeader *header = subclass_get_header(hwnd);
    if (!header) {
        return FALSE;
    }

    UINT remove_index = 0;

    if (!subclass_find_entry(header, proc, subclass_id, &remove_index)) {
        return FALSE;
    }

    for (UINT i = remove_index; i + 1u < header->count; i++) {
        header->entries[i] = header->entries[i + 1u];
    }

    header->count--;

    for (SubclassCallFrame *frame = header->active_frame; frame != NULL; frame = frame->previous) {
        if (frame->next_index > remove_index) {
            frame->next_index--;
        }
    }

    subclass_detach_if_empty(hwnd, header);
    return TRUE;
}

LRESULT WINAPI DefSubclassProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (!subclass_ensure_api()) {
        return 0;
    }

    if (!subclass_is_own_thread_window(hwnd)) {
        return g_subclass_api.def_window_proc_w(hwnd, message, wparam, lparam);
    }

    SubclassHeader *header = subclass_get_header(hwnd);
    if (!header) {
        return g_subclass_api.def_window_proc_w(hwnd, message, wparam, lparam);
    }

    return subclass_invoke_next(header, hwnd, message, wparam, lparam);
}

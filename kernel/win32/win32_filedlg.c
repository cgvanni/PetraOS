/* win32_filedlg.c -- comdlg32.dll (GetOpenFileName/GetSaveFileName) and
 * Vista+ COM shell interfaces (IFileOpenDialog, IFileSaveDialog,
 * IFileOperation, IShellItem, IShellItemArray, SHCreateItemFromParsingName),
 * backed by gui_filedlg() and VFS operations.
 *
 * Known gaps:
 *   - 32-bit WoW64 callers are not wired for IShellItem, IFileOpenDialog,
 *     IFileSaveDialog, or IFileOperation (CoCreateInstance in wow64.c returns
 *     REGDB_E_CLASSNOTREG for x64-only shell classes).
 *   - IFileOperation queues up to FO_MAX_OPS (16) single-item operations per
 *     PerformOperations() batch.
 *   - Per-item IFileOperationProgressSink callbacks are not invoked from the
 *     kernel; PerformOperations() returns the failing HRESULT directly.
 *   - Multi-item operations (RenameItems/MoveItems/CopyItems/DeleteItems),
 *     NewItem, Advise/Unadvise, progress UI setters, and property setters
 *     return E_NOTIMPL via named STUB entries.
 *   - GetOpenFileNameA/W and GetSaveFileNameA/W reject custom hook/template
 *     flags (OFN_ENABLEHOOK, OFN_ENABLETEMPLATE, OFN_ENABLETEMPLATEHANDLE)
 *     with ERROR_CALL_NOT_IMPLEMENTED and do not filter directory entries by
 *     lpstrFilter.
 */
#include "win32_int.h"

#define HRESULT_CANCELLED   0x800704C7ull /* HRESULT_FROM_WIN32(ERROR_CANCELLED) */
#define FOS_OVERWRITEPROMPT 0x00000002u
#define FOS_PICKFOLDERS     0x00000020u
#define OFN_OVERWRITEPROMPT 0x00000002u

#define SI_MAGIC 0x5045545241534931ull /* "PETRASI1" */
#define FD_MAGIC 0x5045545241464431ull /* "PETRAFD1" */
#define FO_MAGIC 0x5045545241464F31ull /* "PETRAFO1" */

/* User-heap layout of IShellItem (352 bytes):
   [0]      = vtbl ptr (-> +8)
   [8..71]  = 8-slot vtable
   [72..79] = SI_MAGIC
   [80..339]= char path[260] */
#define SI_OFF_MAGIC 72
#define SI_OFF_PATH  80
#define SI_SIZE      352

/* User-heap layout of IShellItemArray (384 bytes):
   [0]       = vtbl ptr (-> +8)
   [8..103]  = 12-slot vtable
   [104..363]= char path[260] */
#define SIA_OFF_PATH 104
#define SIA_SIZE     384

/* User-heap layout of IFileOpenDialog / IFileSaveDialog (1408 bytes):
   [0]        = vtbl ptr (-> +8)
   [8..263]   = 32-slot vtable
   [264..1399]= FdState */
typedef struct FdState {
    u64 magic;
    u32 is_save;
    u32 options;
    u32 filter_idx;
    u32 has_result;
    char title[128];
    char dir[VFS_PATH];
    char name[256];
    char def_ext[32];
    char result[VFS_PATH];
} FdState;

#define FD_OFF_STATE 264
#define FD_SIZE      (FD_OFF_STATE + sizeof(FdState))

static u64 si_create(const char *path)
{
    u64 mem = heap_alloc(SI_SIZE, HEAP_ZERO_MEMORY);
    if (!mem) {
        return 0;
    }

    u64 *obj = (u64 *)mem;
    u64 *vt = (u64 *)(mem + 8);
    vt[0] = builtin_fn(-1, "_PetraSiQI");
    vt[1] = builtin_fn(-1, "_PetraMmAddRef");
    vt[2] = builtin_fn(-1, "_PetraMmRelease");
    vt[3] = builtin_fn(-1, "_PetraShNotImpl"); /* BindToHandler */
    vt[4] = builtin_fn(-1, "_PetraSiParent");  /* GetParent */
    vt[5] = builtin_fn(-1, "_PetraSiName");    /* GetDisplayName */
    vt[6] = builtin_fn(-1, "_PetraSiAttrs");   /* GetAttributes */
    vt[7] = builtin_fn(-1, "_PetraSiCompare"); /* Compare */
    *obj = (u64)vt;
    *(u64 *)(mem + SI_OFF_MAGIC) = SI_MAGIC;
    kstrlcpy((char *)(mem + SI_OFF_PATH), path ? path : "", MAX_PATH);
    return mem;
}

static int si_read_path(u64 psi, char *out, usize cap)
{
    if (!psi || !uok(psi, SI_SIZE, 0)) {
        return 0;
    }

    if (*(const u64 *)(psi + SI_OFF_MAGIC) != SI_MAGIC) {
        return 0;
    }

    kstrlcpy(out, (const char *)(psi + SI_OFF_PATH), cap);
    return 1;
}

static const u8 k_iid_unknown[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                     0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
static const u8 k_iid_shellitem[16] = {0x1E, 0x6D, 0x82, 0x43, 0x18, 0xE7, 0xEE, 0x42,
                                       0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE};
static const u8 k_iid_shellitemarray[16] = {0xB6, 0xEA, 0x3E, 0xB6, 0x4A, 0x3A, 0xE6, 0x4C,
                                            0x9B, 0x48, 0x7A, 0x50, 0x82, 0x46, 0x8A, 0xD2};

static int riid_is_si(u64 riid_va)
{
    if (!riid_va || !uok(riid_va, 16, 0)) {
        return 0;
    }

    const u8 *g = (const u8 *)riid_va;
    return memcmp(g, k_iid_unknown, 16) == 0 || memcmp(g, k_iid_shellitem, 16) == 0;
}

u64 si_qi(u64 *a)
{
    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[2] = 0;

    if (!a[1] || !uok(a[1], 16, 0)) {
        return E_NOINTERFACE;
    }

    const u8 *g = (const u8 *)a[1];
    if (memcmp(g, k_iid_unknown, 16) == 0 || memcmp(g, k_iid_shellitem, 16) == 0 ||
        memcmp(g, k_iid_shellitemarray, 16) == 0) {
        *(u64 *)a[2] = a[0];
        return S_OK;
    }

    return E_NOINTERFACE;
}

u64 si_parent(u64 *a)
{
    char path[MAX_PATH];

    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[1] = 0;

    if (!si_read_path(a[0], path, sizeof path)) {
        return E_FAIL;
    }

    usize n = kstrlen(path);
    while (n > 3 && (path[n - 1] == '\\' || path[n - 1] == '/')) {
        path[--n] = 0;
    }
    while (n > 3 && path[n - 1] != '\\' && path[n - 1] != '/') {
        n--;
    }

    if (n <= 3) {
        return E_FAIL;
    }

    path[n - 1] = 0;

    u64 p = si_create(path);
    if (!p) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[1] = p;
    return 0;
}

u64 si_get_display_name(u64 *a) /* (this, sigdnName, ppszName) */
{
    char path[MAX_PATH];

    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[2] = 0;

    if (!si_read_path(a[0], path, sizeof path)) {
        return E_FAIL;
    }

    const char *src = path;

    if ((u32)a[1] == SIGDN_NORMALDISPLAY) {
        const char *leaf = path;
        for (const char *p = path; *p; p++) {
            if ((*p == '\\' || *p == '/') && p[1]) {
                leaf = p + 1;
            }
        }
        src = leaf;
    }

    usize len = kstrlen(src);

    u64 ws = heap_alloc((len + 1) * 2ull, 0);
    if (!ws) {
        return E_OUTOFMEMORY;
    }

    uwrite_chars(ws, src, len + 1, 1);
    *(u64 *)a[2] = ws;
    return 0;
}

u64 si_get_attrs(u64 *a) /* (this, sfgaoMask, psfgaoAttribs) */
{
    char path[MAX_PATH];

    if (!a[2] || !uok(a[2], 4, 1)) {
        return E_INVALIDARG;
    }

    if (!si_read_path(a[0], path, sizeof path)) {
        return E_FAIL;
    }

    u32 attr = SFGAO_FILESYSTEM;
    FsStat st;

    if (vfs_stat(path, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
        attr |= SFGAO_FOLDER;
    }

    u32 masked = attr & (u32)a[1];
    *(u32 *)a[2] = masked;
    return masked == (u32)a[1] ? S_OK : S_FALSE;
}

u64 si_compare(u64 *a) /* (this, psi, hint, piOrder) */
{
    char p1[MAX_PATH], p2[MAX_PATH];

    if (!a[3] || !uok(a[3], 4, 1)) {
        return E_INVALIDARG;
    }

    if (!si_read_path(a[0], p1, sizeof p1) || !si_read_path(a[1], p2, sizeof p2)) {
        return E_FAIL;
    }

    int c = kstricmp(p1, p2);
    *(i32 *)a[3] = c < 0 ? -1 : c > 0 ? 1 : 0;
    return c == 0 ? S_OK : S_FALSE;
}

u64 SHCreateItemFromParsingName(u64 *a) /* (pszPath, pbc, riid, ppv) */
{
    if (!a[0] || !a[3] || !uok(a[3], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[3] = 0;

    if (!riid_is_si(a[2])) {
        return E_NOINTERFACE;
    }

    char path[MAX_PATH];

    if (ucopy(a[0], 1, path, sizeof path) < 0 || !path[0]) {
        return E_INVALIDARG;
    }

    u64 item = si_create(path);
    if (!item) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[3] = item;
    return 0;
}

static u64 sia_create(const char *path)
{
    u64 mem = heap_alloc(SIA_SIZE, HEAP_ZERO_MEMORY);
    if (!mem) {
        return 0;
    }

    u64 *obj = (u64 *)mem;
    u64 *vt = (u64 *)(mem + 8);
    vt[0] = builtin_fn(-1, "_PetraSiQI");
    vt[1] = builtin_fn(-1, "_PetraMmAddRef");
    vt[2] = builtin_fn(-1, "_PetraMmRelease");
    vt[3] = builtin_fn(-1, "_PetraShNotImpl");
    vt[4] = builtin_fn(-1, "_PetraShNotImpl");
    vt[5] = builtin_fn(-1, "_PetraShNotImpl");
    vt[6] = builtin_fn(-1, "_PetraShNotImpl");
    vt[7] = builtin_fn(-1, "_PetraSiaCount");
    vt[8] = builtin_fn(-1, "_PetraSiaItemAt");
    vt[9] = builtin_fn(-1, "_PetraShNotImpl");
    *obj = (u64)vt;
    kstrlcpy((char *)(mem + SIA_OFF_PATH), path ? path : "", MAX_PATH);
    return mem;
}

u64 sia_get_count(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_INVALIDARG;
    }

    *(u32 *)a[1] = 1;
    return 0;
}

u64 sia_get_item_at(u64 *a)
{
    if (!a[0] || !uok(a[0], SIA_SIZE, 0) || !a[2] || !uok(a[2], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[2] = 0;

    if ((u32)a[1] != 0) {
        return E_INVALIDARG;
    }

    u64 item = si_create((const char *)(a[0] + SIA_OFF_PATH));
    if (!item) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[2] = item;
    return 0;
}

/* ------------------------------------------- IFileOpenDialog / IFileSaveDialog */

static FdState *fd_state(u64 self)
{
    if (!self || !uok(self, FD_SIZE, 1)) {
        return NULL;
    }

    FdState *st = (FdState *)(self + FD_OFF_STATE);
    return st->magic == FD_MAGIC ? st : NULL;
}

u64 fd_qi(u64 *a) /* (this, riid, ppv) */
{
    static const u8 k_iids[][16] = {
        /* IUnknown */
        {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
         0x46},
        /* IModalWindow */
        {0x57, 0x16, 0xDB, 0xB4, 0xD7, 0x70, 0x5E, 0x48, 0x8E, 0x3E, 0x6F, 0xCB, 0x5A, 0x5C, 0x18,
         0x02},
        /* IFileDialog */
        {0x36, 0x51, 0xF8, 0x42, 0x7E, 0xDB, 0x9C, 0x43, 0x85, 0xF1, 0xE4, 0x07, 0x5D, 0x13, 0x5F,
         0xC8},
        /* IFileDialog2 */
        {0xC7, 0x4F, 0x74, 0x61, 0xB5, 0x85, 0x91, 0x47, 0xA9, 0xB0, 0x27, 0x22, 0x76, 0x30, 0x9B,
         0x13},
        /* IFileOpenDialog */
        {0x88, 0x72, 0x7C, 0xD5, 0xAD, 0xD4, 0x68, 0x47, 0xBE, 0x02, 0x9D, 0x96, 0x95, 0x32, 0xD9,
         0x60},
        /* IFileSaveDialog */
        {0x23, 0xCD, 0xBC, 0x84, 0xDE, 0x5F, 0xDB, 0x4C, 0xAE, 0xA4, 0xAF, 0x64, 0xB8, 0x3D, 0x78,
         0xAB},
    };

    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[2] = 0;

    if (!a[1] || !uok(a[1], 16, 0)) {
        return E_INVALIDARG;
    }

    u8 iid[16];
    memcpy(iid, (const void *)a[1], 16);
    for (usize i = 0; i < sizeof k_iids / sizeof k_iids[0]; i++) {
        if (memcmp(iid, k_iids[i], 16) == 0) {
            *(u64 *)a[2] = a[0];
            return 0;
        }
    }
    return E_NOINTERFACE;
}

u64 fd_show(u64 *a) /* (this, hwndOwner) */
{
    FdState *st = fd_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    char title[128], dir[VFS_PATH], name[256], def_ext[32], out[VFS_PATH];
    kstrlcpy(title, st->title, sizeof title);
    kstrlcpy(dir, st->dir, sizeof dir);
    kstrlcpy(name, st->name, sizeof name);
    kstrlcpy(def_ext, st->def_ext, sizeof def_ext);

    int mode = (st->options & FOS_PICKFOLDERS) ? 2 : (st->is_save ? 1 : 0);
    if (mode == 1 && (st->options & FOS_OVERWRITEPROMPT)) {
        mode |= GUI_FILEDLG_OVERWRITE_PROMPT;
    }

    int ok = gui_filedlg(title, mode, dir, name, def_ext, g_proc, out, sizeof out);

    st = fd_state(a[0]); /* revalidate after blocking */
    if (!st) {
        return E_FAIL;
    }

    if (!ok) {
        return HRESULT_CANCELLED;
    }

    kstrlcpy(st->result, out, sizeof st->result);
    st->has_result = 1;
    return S_OK;
}

u64 fd_set_type_idx(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    st->filter_idx = (u32)a[1];
    return 0;
}

u64 fd_get_type_idx(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st || !a[1] || !uok(a[1], 4, 1)) {
        return E_INVALIDARG;
    }

    *(u32 *)a[1] = st->filter_idx ? st->filter_idx : 1u;
    return 0;
}

u64 fd_advise(u64 *a)
{
    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = 1;
    }

    return 0;
}

u64 fd_set_opts(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    st->options = (u32)a[1];
    return 0;
}

u64 fd_get_opts(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st || !a[1] || !uok(a[1], 4, 1)) {
        return E_INVALIDARG;
    }

    *(u32 *)a[1] = st->options;
    return 0;
}

u64 fd_set_folder(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    char path[MAX_PATH];

    if (si_read_path(a[1], path, sizeof path)) {
        kstrlcpy(st->dir, path, sizeof st->dir);
    }

    return 0;
}

u64 fd_get_folder(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st || !a[1] || !uok(a[1], 8, 1)) {
        return E_INVALIDARG;
    }

    const char *dir = st->dir[0] ? st->dir : (fs_mounted() ? "C:\\Home" : "C:\\");

    u64 item = si_create(dir);
    if (!item) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[1] = item;
    return 0;
}

u64 fd_set_name(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    if (a[1]) {
        ucopy(a[1], 1, st->name, sizeof st->name);
    } else {
        st->name[0] = 0;
    }

    return 0;
}

u64 fd_get_name(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st || !a[1] || !uok(a[1], 8, 1)) {
        return E_INVALIDARG;
    }

    usize len = kstrlen(st->name);

    u64 ws = heap_alloc((len + 1) * 2ull, 0);
    if (!ws) {
        return E_OUTOFMEMORY;
    }

    uwrite_chars(ws, st->name, len + 1, 1);
    *(u64 *)a[1] = ws;
    return 0;
}

u64 fd_set_title(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    if (a[1]) {
        ucopy(a[1], 1, st->title, sizeof st->title);
    } else {
        st->title[0] = 0;
    }

    return 0;
}

u64 fd_get_result(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st || !a[1] || !uok(a[1], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[1] = 0;

    if (!st->has_result) {
        return E_FAIL;
    }

    u64 item = si_create(st->result);
    if (!item) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[1] = item;
    return 0;
}

u64 fd_set_def_ext(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    if (a[1]) {
        ucopy(a[1], 1, st->def_ext, sizeof st->def_ext);
    } else {
        st->def_ext[0] = 0;
    }

    return 0;
}

u64 fd_get_results(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st || !a[1] || !uok(a[1], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[1] = 0;

    if (!st->has_result) {
        return E_FAIL;
    }

    u64 arr = sia_create(st->result);
    if (!arr) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[1] = arr;
    return 0;
}

u64 fd_set_save_as(u64 *a)
{
    FdState *st = fd_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    char path[MAX_PATH];

    if (si_read_path(a[1], path, sizeof path)) {
        const char *leaf = path;
        for (const char *p = path; *p; p++) {
            if (*p == '\\' || *p == '/') {
                leaf = p + 1;
            }
        }
        kstrlcpy(st->name, leaf, sizeof st->name);

        if (leaf > path) {
            usize dl = (usize)(leaf - path);
            if (dl > 3 && (path[dl - 1] == '\\' || path[dl - 1] == '/')) {
                dl--;
            }

            if (dl >= sizeof st->dir) {
                dl = sizeof st->dir - 1;
            }

            memcpy(st->dir, path, dl);
            st->dir[dl] = 0;
        }
    }

    return 0;
}

/* ------------------------------------------- IFileOperation */

#define FO_MAX_OPS    16
#define FO_OP_MOVE    1u
#define FO_OP_COPY    2u
#define FO_OP_RENAME  3u
#define FO_OP_DELETE  4u
#define FO_VTBL_SLOTS 23
#define FO_OFF_STATE  (8 + FO_VTBL_SLOTS * 8)

typedef struct FoOp {
    u32 kind;
    char src[VFS_PATH];
    char dst[VFS_PATH];
} FoOp;

typedef struct FoState {
    u64 magic;
    u32 refs;
    u32 flags;
    u32 aborted;
    u32 op_count;
    FoOp ops[FO_MAX_OPS];
} FoState;

#define FO_SIZE (FO_OFF_STATE + sizeof(FoState))

static u32 s_fo_full_logs;

/* CLSID_FileOperation {3ad05575-8857-4850-9277-11b85bdb8e09} */
static const u8 k_clsid_fileop[16] = {0x75, 0x55, 0xD0, 0x3A, 0x57, 0x88, 0x50, 0x48,
                                      0x92, 0x77, 0x11, 0xB8, 0x5B, 0xDB, 0x8E, 0x09};
/* IID_IFileOperation {947aab5f-0a5c-4c13-b4d6-4bf7836fc9f8} */
static const u8 k_iid_fileop[16] = {0x5F, 0xAB, 0x7A, 0x94, 0x5C, 0x0A, 0x13, 0x4C,
                                    0xB4, 0xD6, 0x4B, 0xF7, 0x83, 0x6F, 0xC9, 0xF8};

static FoState *fo_state(u64 self)
{
    if (!self || !uok(self, FO_SIZE, 1)) {
        return NULL;
    }

    FoState *st = (FoState *)(self + FO_OFF_STATE);
    return st->magic == FO_MAGIC ? st : NULL;
}

static int riid_is_fileop(u64 riid_va)
{
    if (!riid_va || !uok(riid_va, 16, 0)) {
        return 0;
    }

    const u8 *g = (const u8 *)riid_va;
    return memcmp(g, k_iid_unknown, 16) == 0 || memcmp(g, k_iid_fileop, 16) == 0;
}

static u64 fo_fs_hr(int e)
{
    switch (e) {
    case FS_ENOENT: return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    case FS_EEXIST: return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
    case FS_ENOSPC: return HRESULT_FROM_WIN32(ERROR_DISK_FULL);
    case FS_EINVAL: return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
    case FS_ENOTDIR: return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    case FS_EISDIR: return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
    case FS_ENOTEMPTY: return HRESULT_FROM_WIN32(ERROR_DIR_NOT_EMPTY);
    case FS_EBUSY: return HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
    case FS_ENOMEM: return E_OUTOFMEMORY;
    case FS_ENODEV: return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    case VFS_EROFS: return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
    case VFS_EMAPPED: return HRESULT_FROM_WIN32(ERROR_USER_MAPPED_FILE);
    }
    return HRESULT_FROM_WIN32(ERROR_IO_DEVICE);
}

static const char *fo_basename(const char *path)
{
    const char *leaf = path;
    for (const char *p = path; *p; p++) {
        if (*p == '\\' || *p == '/') {
            leaf = p + 1;
        }
    }
    return leaf;
}

static int fo_valid_leaf(const char *leaf)
{
    if (!leaf || !leaf[0]) {
        return 0;
    }

    if ((leaf[0] == '.' && leaf[1] == 0) || (leaf[0] == '.' && leaf[1] == '.' && leaf[2] == 0)) {
        return 0;
    }

    for (const char *p = leaf; *p; p++) {
        if (*p == '\\' || *p == '/' || *p == ':') {
            return 0;
        }
    }
    return 1;
}

static int fo_build_dest(const char *dst_dir, const char *src_path, u64 opt_name_va,
                         int require_name, char *out)
{
    char dir[VFS_PATH];
    char leaf[MAX_PATH];
    char joined[VFS_PATH];

    if (!vfs_full(dst_dir, dir)) {
        return 0;
    }

    leaf[0] = 0;

    if (opt_name_va) {
        if (ucopy(opt_name_va, 1, leaf, sizeof leaf) < 0) {
            return 0;
        }
    }

    if (!leaf[0]) {
        if (require_name) {
            return 0;
        }

        kstrlcpy(leaf, fo_basename(src_path), sizeof leaf);
    }

    if (!fo_valid_leaf(leaf)) {
        return 0;
    }

    usize dir_len = kstrlen(dir);
    usize leaf_len = kstrlen(leaf);
    int need_sep = (dir_len > 0 && dir[dir_len - 1] != '\\') ? 1 : 0;

    if (dir_len + (usize)need_sep + leaf_len + 1 > sizeof joined) {
        return 0;
    }

    memcpy(joined, dir, dir_len);

    if (need_sep) {
        joined[dir_len++] = '\\';
    }

    memcpy(joined + dir_len, leaf, leaf_len + 1);
    return vfs_full(joined, out);
}

static void fo_log_queue_full(void)
{
    if (s_fo_full_logs < 4) {
        s_fo_full_logs++;
        kprintf("fileop: %s exceeded FO_MAX_OPS (%u)\n", g_proc_name, (u32)FO_MAX_OPS);
    }
}

u64 fo_qi(u64 *a) /* (this, riid, ppv) */
{
    FoState *st = fo_state(a[0]);
    if (!st || !a[2] || !uok(a[2], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[2] = 0;

    if (!riid_is_fileop(a[1])) {
        return E_NOINTERFACE;
    }

    st->refs++;
    *(u64 *)a[2] = a[0];
    return S_OK;
}

u64 fo_addref(u64 *a)
{
    FoState *st = fo_state(a[0]);
    if (!st) {
        return 0;
    }

    return ++st->refs;
}

u64 fo_release(u64 *a)
{
    FoState *st = fo_state(a[0]);
    if (!st) {
        return 0;
    }

    if (st->refs > 1) {
        return --st->refs;
    }

    st->magic = 0;
    st->refs = 0;
    heap_free(a[0]);
    return 0;
}

u64 fo_set_flags(u64 *a) /* (this, dwOperationFlags) */
{
    FoState *st = fo_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    st->flags = (u32)a[1];
    return S_OK;
}

u64 fo_notimpl(u64 *a)
{
    if (!fo_state(a[0])) {
        return E_INVALIDARG;
    }

    return E_NOTIMPL;
}

static u64 fo_queue_move_copy(u64 *a, u32 kind) /* (this, psiItem, psiDestFolder, pszName, sink) */
{
    FoState *st = fo_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    if (st->op_count >= FO_MAX_OPS) {
        fo_log_queue_full();
        return E_OUTOFMEMORY;
    }

    char raw_src[MAX_PATH];
    char raw_dir[MAX_PATH];
    char src[VFS_PATH];
    char dst[VFS_PATH];

    if (!si_read_path(a[1], raw_src, sizeof raw_src) ||
        !si_read_path(a[2], raw_dir, sizeof raw_dir) || !vfs_full(raw_src, src) ||
        !fo_build_dest(raw_dir, src, a[3], 0, dst)) {
        return E_INVALIDARG;
    }

    FoOp *op = &st->ops[st->op_count++];
    op->kind = kind;
    kstrlcpy(op->src, src, sizeof op->src);
    kstrlcpy(op->dst, dst, sizeof op->dst);
    return S_OK;
}

u64 fo_move_item(u64 *a) { return fo_queue_move_copy(a, FO_OP_MOVE); }

u64 fo_copy_item(u64 *a) { return fo_queue_move_copy(a, FO_OP_COPY); }

u64 fo_rename_item(u64 *a) /* (this, psiItem, pszNewName, sink) */
{
    FoState *st = fo_state(a[0]);
    if (!st || !a[2]) {
        return E_INVALIDARG;
    }

    if (st->op_count >= FO_MAX_OPS) {
        fo_log_queue_full();
        return E_OUTOFMEMORY;
    }

    char raw_src[MAX_PATH];
    char src[VFS_PATH];
    char dir[VFS_PATH];
    char dst[VFS_PATH];

    if (!si_read_path(a[1], raw_src, sizeof raw_src) || !vfs_full(raw_src, src)) {
        return E_INVALIDARG;
    }

    usize n = kstrlen(src);
    while (n > 3 && src[n - 1] != '\\') {
        n--;
    }

    usize dir_len = n > 3 ? n - 1 : 3;
    memcpy(dir, src, dir_len);
    dir[dir_len] = 0;

    if (!fo_build_dest(dir, src, a[2], 1, dst)) {
        return E_INVALIDARG;
    }

    FoOp *op = &st->ops[st->op_count++];
    op->kind = FO_OP_RENAME;
    kstrlcpy(op->src, src, sizeof op->src);
    kstrlcpy(op->dst, dst, sizeof op->dst);
    return S_OK;
}

u64 fo_delete_item(u64 *a) /* (this, psiItem, sink) */
{
    FoState *st = fo_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    if (st->op_count >= FO_MAX_OPS) {
        fo_log_queue_full();
        return E_OUTOFMEMORY;
    }

    char raw_src[MAX_PATH];
    char src[VFS_PATH];

    if (!si_read_path(a[1], raw_src, sizeof raw_src) || !vfs_full(raw_src, src)) {
        return E_INVALIDARG;
    }

    FoOp *op = &st->ops[st->op_count++];
    op->kind = FO_OP_DELETE;
    kstrlcpy(op->src, src, sizeof op->src);
    op->dst[0] = 0;
    return S_OK;
}

u64 fo_perform(u64 *a) /* (this) */
{
    FoState *st = fo_state(a[0]);
    if (!st) {
        return E_INVALIDARG;
    }

    u32 op_count = st->op_count < FO_MAX_OPS ? st->op_count : FO_MAX_OPS;
    u32 flags = st->flags;
    u32 aborted = 0;
    u64 hr = S_OK;

    st->aborted = 0;
    st->op_count = 0;

    for (u32 i = 0; i < op_count; i++) {
        st = fo_state(a[0]);
        if (!st) {
            return E_FAIL;
        }

        /* FoState lives in user memory: copy, NUL-terminate, and re-normalize paths. */
        FoOp op = st->ops[i];
        op.src[VFS_PATH - 1] = 0;
        op.dst[VFS_PATH - 1] = 0;

        char src[VFS_PATH];
        char dst[VFS_PATH];
        int e = FS_OK;

        if (!vfs_full(op.src, src)) {
            e = FS_EINVAL;
        } else if (op.kind == FO_OP_MOVE || op.kind == FO_OP_RENAME) {
            if (!vfs_full(op.dst, dst)) {
                e = FS_EINVAL;
            } else if (src[0] != dst[0]) {
                if (hr == S_OK) {
                    hr = HRESULT_FROM_WIN32(ERROR_NOT_SAME_DEVICE);
                }

                aborted = 1;

                if (flags & FOFX_EARLYFAILURE) {
                    break;
                }

                continue;
            } else if (kstrcmp(src, dst) == 0) {
                FsStat fst;
                e = vfs_stat(src, &fst);
            } else {
                e = vfs_rename(src, dst);
                if (e == FS_EEXIST && (flags & FOF_NOCONFIRMATION) && !vfs_same_path(src, dst)) {
                    e = vfs_replace(dst, src, NULL);
                }

                if (e == FS_OK) {
                    FsStat fst;
                    int is_dir = (vfs_stat(dst, &fst) == FS_OK && (fst.attr & FS_ATTR_DIR)) ? 1 : 0;
                    file32_dir_watch_notify_rename(src, dst, is_dir);
                }
            }
        } else if (op.kind == FO_OP_COPY) {
            if (!vfs_full(op.dst, dst)) {
                e = FS_EINVAL;
            } else {
                FsStat dst_st;
                int existed = (vfs_stat(dst, &dst_st) == FS_OK);
                int excl = (flags & FOF_NOCONFIRMATION) ? 0 : 1;

                e = vfs_copy(src, dst, excl, NULL);
                if (e == FS_OK) {
                    file32_dir_watch_notify_ex(
                        dst, existed ? FILE_ACTION_MODIFIED : FILE_ACTION_ADDED, 0);
                }
            }
        } else if (op.kind == FO_OP_DELETE) {
            FsStat fst;
            int is_dir = (vfs_stat(src, &fst) == FS_OK && (fst.attr & FS_ATTR_DIR)) ? 1 : 0;

            e = vfs_remove(src, is_dir);
            if (e == FS_OK) {
                file32_dir_watch_notify_ex(src, FILE_ACTION_REMOVED, is_dir);
            }
        } else {
            e = FS_EINVAL;
        }

        if (e != FS_OK) {
            if (hr == S_OK) {
                hr = fo_fs_hr(e);
            }

            aborted = 1;

            if (flags & FOFX_EARLYFAILURE) {
                break;
            }
        }
    }

    st = fo_state(a[0]);
    if (st) {
        st->aborted = aborted;
    }

    return hr;
}

u64 fo_get_aborted(u64 *a) /* (this, pfAnyOperationsAborted) */
{
    FoState *st = fo_state(a[0]);
    if (!st || !a[1] || !uok(a[1], 4, 1)) {
        return E_INVALIDARG;
    }

    *(u32 *)a[1] = st->aborted ? 1u : 0u;
    return S_OK;
}

static int win32_co_create_fileop(u64 riid_va, u64 ppv, u64 *out_hr)
{
    if (!riid_is_fileop(riid_va)) {
        *out_hr = E_NOINTERFACE;
        return 1;
    }

    u64 mem = heap_alloc(FO_SIZE, HEAP_ZERO_MEMORY);
    if (!mem) {
        *out_hr = E_OUTOFMEMORY;
        return 1;
    }

    u64 *obj = (u64 *)mem;
    u64 *vt = (u64 *)(mem + 8);
    vt[0] = builtin_fn(-1, "_PetraFoQI");
    vt[1] = builtin_fn(-1, "_PetraFoAddRef");
    vt[2] = builtin_fn(-1, "_PetraFoRelease");
    vt[3] = builtin_fn(-1, "_PetraFoAdvise");
    vt[4] = builtin_fn(-1, "_PetraFoUnadvise");
    vt[5] = builtin_fn(-1, "_PetraFoSetFlags");
    vt[6] = builtin_fn(-1, "_PetraFoSetProgressMsg");
    vt[7] = builtin_fn(-1, "_PetraFoSetProgressDlg");
    vt[8] = builtin_fn(-1, "_PetraFoSetProperties");
    vt[9] = builtin_fn(-1, "_PetraFoSetOwnerWnd");
    vt[10] = builtin_fn(-1, "_PetraFoApplyPropsItem");
    vt[11] = builtin_fn(-1, "_PetraFoApplyPropsItems");
    vt[12] = builtin_fn(-1, "_PetraFoRenameItem");
    vt[13] = builtin_fn(-1, "_PetraFoRenameItems");
    vt[14] = builtin_fn(-1, "_PetraFoMoveItem");
    vt[15] = builtin_fn(-1, "_PetraFoMoveItems");
    vt[16] = builtin_fn(-1, "_PetraFoCopyItem");
    vt[17] = builtin_fn(-1, "_PetraFoCopyItems");
    vt[18] = builtin_fn(-1, "_PetraFoDeleteItem");
    vt[19] = builtin_fn(-1, "_PetraFoDeleteItems");
    vt[20] = builtin_fn(-1, "_PetraFoNewItem");
    vt[21] = builtin_fn(-1, "_PetraFoPerform");
    vt[22] = builtin_fn(-1, "_PetraFoGetAborted");

    *obj = (u64)vt;
    FoState *st = (FoState *)(mem + FO_OFF_STATE);
    st->magic = FO_MAGIC;
    st->refs = 1;
    *(u64 *)ppv = mem;
    *out_hr = S_OK;
    return 1;
}

/* Called by CoCreateInstance in win32_support.c. Returns 1 if clsid matched (hr in *out_hr). */
int win32_co_create_filedlg(const u8 clsid[16], u64 riid_va, u64 ppv, u64 *out_hr)
{
    static const u8 k_clsid_open[16] = {0x9C, 0x5A, 0x1C, 0xDC, 0x8A, 0xE8, 0xDE, 0x4D,
                                        0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7};
    static const u8 k_clsid_save[16] = {0xF3, 0xE2, 0xB4, 0xC0, 0x21, 0xBA, 0x73, 0x47,
                                        0x8D, 0xBA, 0x33, 0x5E, 0xC9, 0x46, 0xEB, 0x8B};

    if (memcmp(clsid, k_clsid_fileop, 16) == 0) {
        return win32_co_create_fileop(riid_va, ppv, out_hr);
    }

    int is_save = -1;

    if (memcmp(clsid, k_clsid_open, 16) == 0) {
        is_save = 0;
    } else if (memcmp(clsid, k_clsid_save, 16) == 0) {
        is_save = 1;
    } else {
        return 0;
    }

    u64 mem = heap_alloc(FD_SIZE, HEAP_ZERO_MEMORY);
    if (!mem) {
        *out_hr = E_OUTOFMEMORY;
        return 1;
    }

    u64 *obj = (u64 *)mem;
    u64 *vt = (u64 *)(mem + 8);
    u64 f_ok = builtin_fn(-1, "_PetraMmOk");
    u64 f_ni = builtin_fn(-1, "_PetraShNotImpl");
    vt[0] = builtin_fn(-1, "_PetraFdQI");
    vt[1] = builtin_fn(-1, "_PetraMmAddRef");
    vt[2] = builtin_fn(-1, "_PetraMmRelease");
    vt[3] = builtin_fn(-1, "_PetraFdShow");
    vt[4] = f_ok; /* SetFileTypes */
    vt[5] = builtin_fn(-1, "_PetraFdSetTypeIdx");
    vt[6] = builtin_fn(-1, "_PetraFdGetTypeIdx");
    vt[7] = builtin_fn(-1, "_PetraFdAdvise");
    vt[8] = f_ok; /* Unadvise */
    vt[9] = builtin_fn(-1, "_PetraFdSetOpts");
    vt[10] = builtin_fn(-1, "_PetraFdGetOpts");
    vt[11] = builtin_fn(-1, "_PetraFdSetFolder");
    vt[12] = builtin_fn(-1, "_PetraFdSetFolder");
    vt[13] = builtin_fn(-1, "_PetraFdGetFolder");
    vt[14] = f_ni; /* GetCurrentSelection */
    vt[15] = builtin_fn(-1, "_PetraFdSetName");
    vt[16] = builtin_fn(-1, "_PetraFdGetName");
    vt[17] = builtin_fn(-1, "_PetraFdSetTitle");
    vt[18] = f_ok; /* SetOkButtonLabel */
    vt[19] = f_ok; /* SetFileNameLabel */
    vt[20] = builtin_fn(-1, "_PetraFdGetResult");
    vt[21] = f_ok; /* AddPlace */
    vt[22] = builtin_fn(-1, "_PetraFdSetDefExt");
    vt[23] = f_ok; /* Close */
    vt[24] = f_ok; /* SetClientGuid */
    vt[25] = f_ok; /* ClearClientData */
    vt[26] = f_ok; /* SetFilter */

    if (!is_save) {
        vt[27] = builtin_fn(-1, "_PetraFdGetResults");
        vt[28] = builtin_fn(-1, "_PetraFdGetResults");
        vt[29] = f_ni;
        vt[30] = f_ni;
        vt[31] = f_ni;
    } else {
        vt[27] = builtin_fn(-1, "_PetraFdSetSaveAs");
        vt[28] = f_ok;
        vt[29] = f_ok;
        vt[30] = f_ni;
        vt[31] = f_ok;
    }

    *obj = (u64)vt;
    FdState *st = (FdState *)(mem + FD_OFF_STATE);
    st->magic = FD_MAGIC;
    st->is_save = (u32)is_save;
    st->options = is_save ? FOS_OVERWRITEPROMPT : 0u;
    st->filter_idx = 1;
    *(u64 *)ppv = mem;
    *out_hr = 0;
    return 1;
}

/* ------------------------------------------- comdlg32.dll GetOpen/SaveFileName */

static u64 common_file_dlg(u64 ofn_va, int wide, int save)
{
    if (!ofn_va || !uok(ofn_va, OPENFILENAME_SIZE_VERSION_400W, 1)) {
        return 0;
    }

    WinOpenFileName ofn;
    memset(&ofn, 0, sizeof ofn);

    u32 sz = *(const u32 *)ofn_va;
    if (sz < OPENFILENAME_SIZE_VERSION_400W) {
        return 0;
    }

    usize cp = sz < sizeof ofn ? sz : sizeof ofn;
    if (!uok(ofn_va, cp, 1)) {
        return 0;
    }

    memcpy(&ofn, (const void *)ofn_va, cp);

    u32 filter_idx = ofn.filter_index;
    u64 lpstrFile = ofn.file;
    u32 nMaxFile = ofn.max_file;
    u64 lpFileTitle = ofn.file_title;
    u32 nMaxFileTitle = ofn.max_file_title;
    u64 lpInitDir = ofn.initial_dir;
    u64 lpTitle = ofn.title;
    u32 flags = ofn.flags;
    u64 lpDefExt = ofn.def_ext;

    if (!lpstrFile || nMaxFile < 2) {
        return 0;
    }

    if (flags & (OFN_ENABLEHOOK | OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE)) {
        return fail(ERROR_CALL_NOT_IMPLEMENTED);
    }

    if (!vm_user_fill(lpstrFile, (u64)nMaxFile << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (lpFileTitle && nMaxFileTitle > 0u &&
        !vm_user_fill(lpFileTitle, (u64)nMaxFileTitle << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    char init_file[VFS_PATH], dir[VFS_PATH], name[256], title[128], def_ext[32], out[VFS_PATH];
    init_file[0] = dir[0] = name[0] = title[0] = def_ext[0] = 0;
    ucopy(lpstrFile, wide, init_file, sizeof init_file);

    if (lpInitDir) {
        ucopy(lpInitDir, wide, dir, sizeof dir);
    }

    if (lpTitle) {
        ucopy(lpTitle, wide, title, sizeof title);
    }

    if (lpDefExt) {
        ucopy(lpDefExt, wide, def_ext, sizeof def_ext);
    }

    if (g_thread->fill_len) {
        return 0;
    }

    if (init_file[0]) {
        const char *leaf = init_file;
        for (const char *p = init_file; *p; p++) {
            if (*p == '\\' || *p == '/') {
                leaf = p + 1;
            }
        }
        kstrlcpy(name, leaf, sizeof name);

        if (leaf > init_file && !dir[0]) {
            usize dl = (usize)(leaf - init_file);
            if (dl > 3 && (init_file[dl - 1] == '\\' || init_file[dl - 1] == '/')) {
                dl--;
            }

            if (dl >= sizeof dir) {
                dl = sizeof dir - 1;
            }

            memcpy(dir, init_file, dl);
            dir[dl] = 0;
        }
    }

    int mode = save ? 1 : 0;

    if (save && (flags & OFN_OVERWRITEPROMPT)) {
        mode |= GUI_FILEDLG_OVERWRITE_PROMPT;
    }

    if (!gui_filedlg(title, mode, dir, name, def_ext, g_proc, out, sizeof out)) {
        return 0;
    }

    usize rlen = kstrlen(out);
    if (rlen + 1 > nMaxFile) {
        return 0;
    }

    u16 file_off = 0;
    u16 ext_off = 0;
    for (usize i = 0; i < rlen; i++) {
        if (out[i] == '\\' || out[i] == '/') {
            file_off = (u16)(i + 1);
        }
    }
    for (usize i = file_off; i < rlen; i++) {
        if (out[i] == '.') {
            ext_off = (u16)(i + 1);
        }
    }

    const char *file_title = out + file_off;

    usize file_title_len = kstrlen(file_title);
    if (lpFileTitle && nMaxFileTitle > 0u && file_title_len >= (usize)nMaxFileTitle) {
        file_title_len = (usize)nMaxFileTitle - 1u;
    }

    if (!vm_user_fill(lpstrFile, (rlen + 1) << wide, 1) || !vm_user_fill(ofn_va, cp, 1) ||
        (lpFileTitle && nMaxFileTitle > 0u &&
         !vm_user_fill(lpFileTitle, (file_title_len + 1u) << wide, 1))) {
        return fail(ERROR_NOACCESS);
    }

    if (!uok(lpstrFile, (rlen + 1) << wide, 1) || !uok(ofn_va, cp, 1) ||
        (lpFileTitle && nMaxFileTitle > 0u &&
         !uok(lpFileTitle, (file_title_len + 1u) << wide, 1))) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(lpstrFile, out, rlen + 1, wide);
    WinOpenFileName *user_ofn = (WinOpenFileName *)ofn_va;
    user_ofn->filter_index = filter_idx ? filter_idx : 1u;
    user_ofn->file_offset = file_off;
    user_ofn->file_extension = ext_off;

    if (lpFileTitle && nMaxFileTitle > 0u) {
        uwrite_chars(lpFileTitle, file_title, file_title_len, wide);

        if (wide) {
            ((u16 *)lpFileTitle)[file_title_len] = 0;
        } else {
            ((char *)lpFileTitle)[file_title_len] = 0;
        }
    }

    return 1;
}

u64 GetOpenFileNameA(u64 *a) { return common_file_dlg(a[0], 0, 0); }

u64 GetOpenFileNameW(u64 *a) { return common_file_dlg(a[0], 1, 0); }

u64 GetSaveFileNameA(u64 *a) { return common_file_dlg(a[0], 0, 1); }

u64 GetSaveFileNameW(u64 *a) { return common_file_dlg(a[0], 1, 1); }

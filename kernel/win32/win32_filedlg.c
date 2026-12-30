/* win32_filedlg.c -- comdlg32.dll (GetOpenFileName/GetSaveFileName) and
 * Vista+ COM Common Item Dialog (IFileOpenDialog, IFileSaveDialog, IShellItem,
 * IShellItemArray, SHCreateItemFromParsingName), backed by gui_filedlg().
 */
#include "win32_int.h"

#define HRESULT_CANCELLED   0x800704C7ull /* HRESULT_FROM_WIN32(ERROR_CANCELLED) */
#define FOS_OVERWRITEPROMPT 0x00000002u
#define FOS_PICKFOLDERS     0x00000020u
#define OFN_OVERWRITEPROMPT 0x00000002u

#define SI_MAGIC 0x5045545241534931ull /* "PETRASI1" */
#define FD_MAGIC 0x5045545241464431ull /* "PETRAFD1" */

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

/* Called by CoCreateInstance in win32_support.c. Returns 1 if clsid matched (hr in *out_hr). */
int win32_co_create_filedlg(const u8 clsid[16], u64 ppv, u64 *out_hr)
{
    static const u8 k_clsid_open[16] = {0x9C, 0x5A, 0x1C, 0xDC, 0x8A, 0xE8, 0xDE, 0x4D,
                                        0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7};
    static const u8 k_clsid_save[16] = {0xF3, 0xE2, 0xB4, 0xC0, 0x21, 0xBA, 0x73, 0x47,
                                        0x8D, 0xBA, 0x33, 0x5E, 0xC9, 0x46, 0xEB, 0x8B};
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

    u8 ofn[152];
    memset(ofn, 0, sizeof ofn);

    u32 sz = *(const u32 *)ofn_va;
    if (sz < OPENFILENAME_SIZE_VERSION_400W) {
        return 0;
    }

    usize cp = sz < sizeof ofn ? sz : sizeof ofn;
    if (!uok(ofn_va, cp, 1)) {
        return 0;
    }

    memcpy(ofn, (const void *)ofn_va, cp);

    u64 lpstrFile = *(const u64 *)(ofn + 0x30);
    u32 nMaxFile = *(const u32 *)(ofn + 0x38);
    u64 lpInitDir = *(const u64 *)(ofn + 0x50);
    u64 lpTitle = *(const u64 *)(ofn + 0x58);
    u32 flags = *(const u32 *)(ofn + 0x60);
    u64 lpDefExt = *(const u64 *)(ofn + 0x68);

    if (!lpstrFile || nMaxFile < 2) {
        return 0;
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

    if (!uok(lpstrFile, (rlen + 1) << wide, 1) || !uok(ofn_va, cp, 1)) {
        return 0;
    }

    uwrite_chars(lpstrFile, out, rlen + 1, wide);

    u16 file_off = 0, ext_off = 0;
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
    *(u16 *)(ofn_va + 0x64) = file_off;
    *(u16 *)(ofn_va + 0x66) = ext_off;
    return 1;
}

u64 GetOpenFileNameA(u64 *a) { return common_file_dlg(a[0], 0, 0); }

u64 GetOpenFileNameW(u64 *a) { return common_file_dlg(a[0], 1, 0); }

u64 GetSaveFileNameA(u64 *a) { return common_file_dlg(a[0], 0, 1); }

u64 GetSaveFileNameW(u64 *a) { return common_file_dlg(a[0], 1, 1); }

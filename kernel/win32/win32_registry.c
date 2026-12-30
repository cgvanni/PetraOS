/* win32_registry.c -- advapi32.dll: the registry, kept in memory.
 */
#include "win32_int.h"

#define ERROR_UNSUPPORTED_TYPE 1630

/* --------------------------------------------------- in-memory registry */
#define MAX_REG_KEYS 128
#define MAX_REG_VALS 256
#define REG_NAME_MAX 64
#define REG_DATA_MAX 128

#define REG_SZ        1u
#define REG_EXPAND_SZ 2u
#define REG_BINARY    3u
#define REG_DWORD     4u
#define REG_MULTI_SZ  7u
#define REG_QWORD     11u

typedef struct RegKey {
    int used;
    int parent;
    char name[REG_NAME_MAX];
} RegKey;

typedef struct RegVal {
    int used;
    int key;
    u32 type;
    u32 size;
    char name[REG_NAME_MAX];
    u8 data[REG_DATA_MAX];
} RegVal;

static RegKey s_reg_keys[MAX_REG_KEYS];
static RegVal s_reg_vals[MAX_REG_VALS];
static int s_reg_ready;

static int reg_find_child(int parent, const char *comp)
{
    for (int i = 8; i < MAX_REG_KEYS; i++) {
        if (s_reg_keys[i].used && s_reg_keys[i].parent == parent &&
            !kstricmp(s_reg_keys[i].name, comp)) {
            return i;
        }
    }
    return -1;
}

static int reg_alloc_key(int parent, const char *comp)
{
    for (int i = 8; i < MAX_REG_KEYS; i++) {
        if (!s_reg_keys[i].used) {
            s_reg_keys[i].used = 1;
            s_reg_keys[i].parent = parent;
            kstrlcpy(s_reg_keys[i].name, comp, REG_NAME_MAX);
            return i;
        }
    }
    kprintf("reg: key table full (MAX_REG_KEYS=%d)\n", MAX_REG_KEYS);
    return -1;
}

int reg_walk(int base, const char *sub, int create, int *created_out)
{
    int cur = base;

    if (created_out) {
        *created_out = 0;
    }

    if (!sub || !sub[0]) {
        return cur;
    }

    const char *p = sub;
    while (*p) {
        while (*p == '\\' || *p == '/') {
            p++;
        }

        if (!*p) {
            break;
        }

        char comp[REG_NAME_MAX];
        usize n = 0;
        while (*p && *p != '\\' && *p != '/') {
            if (n + 1 < sizeof comp) {
                comp[n++] = *p;
            }

            p++;
        }
        comp[n] = 0;

        int child = reg_find_child(cur, comp);
        if (child < 0) {
            if (!create) {
                return -1;
            }

            child = reg_alloc_key(cur, comp);
            if (child < 0) {
                return -1;
            }

            if (created_out) {
                *created_out = 1;
            }
        }

        cur = child;
    }
    return cur;
}

static void reg_seed_val(int key, const char *name, u32 type, const void *data, u32 size)
{
    if (key < 0 || size > REG_DATA_MAX) {
        return;
    }

    for (int i = 0; i < MAX_REG_VALS; i++) {
        if (!s_reg_vals[i].used) {
            s_reg_vals[i].used = 1;
            s_reg_vals[i].key = key;
            s_reg_vals[i].type = type;
            s_reg_vals[i].size = size;
            kstrlcpy(s_reg_vals[i].name, name ? name : "", REG_NAME_MAX);

            if (size) {
                memcpy(s_reg_vals[i].data, data, size);
            }

            return;
        }
    }
}

static void reg_seed_str(int key, const char *name, const char *s)
{
    reg_seed_val(key, name, REG_SZ, s, (u32)kstrlen(s) + 1);
}

static void reg_seed_dword(int key, const char *name, u32 v)
{
    reg_seed_val(key, name, REG_DWORD, &v, 4);
}

static void reg_init(void)
{
    if (s_reg_ready) {
        return;
    }

    s_reg_ready = 1;
    static const char *const roots[8] = {"HKCR", "HKCU", "HKLM", "HKU",
                                         "HKPD", "HKCC", "HKDD", "HKCU_LS"};
    for (int i = 0; i < 8; i++) {
        s_reg_keys[i].used = 1;
        s_reg_keys[i].parent = -1;
        kstrlcpy(s_reg_keys[i].name, roots[i], REG_NAME_MAX);
    }
    int cv = reg_walk(2, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 1, NULL);
    reg_seed_str(cv, "ProductName", "PetraOS");
    reg_seed_str(cv, "CurrentBuild", "19045");
    reg_seed_str(cv, "CurrentBuildNumber", "19045");
    reg_seed_str(cv, "CurrentVersion", "6.3");
    reg_seed_str(cv, "SystemRoot", "C:\\Windows");
    reg_seed_dword(cv, "CurrentMajorVersionNumber", 10);
    reg_seed_dword(cv, "CurrentMinorVersionNumber", 0);
    {
        int po = reg_walk(2, "SOFTWARE\\PetraOS", 1, NULL);
        reg_seed_str(po, "Version", PETRA_VERSION);
        reg_seed_str(po, "Build", g_petra_build);
        reg_seed_str(po, "BuildHash", g_petra_build_hash);
        reg_seed_str(po, "BuildDate", g_petra_build_date);
    }
    reg_walk(2, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", 1, NULL);
    reg_walk(2, "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", 1, NULL);
    reg_walk(2, "SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces", 1, NULL);
    reg_walk(2, "SYSTEM\\CurrentControlSet\\Services\\Dnscache\\Parameters", 1, NULL);
    {
        int vk = reg_walk(2, "SOFTWARE\\Khronos\\Vulkan\\Drivers", 1, NULL);

        if (gpu_has_radv_icd()) {
            reg_seed_dword(vk, "C:\\PetraOS\\system\\radeon_icd.x86_64.json", 0);
        } else if (gpudev_has_nvk_icd()) {
            reg_seed_dword(vk, "C:\\PetraOS\\system\\nouveau_icd.x86_64.json", 0);
        }

        reg_seed_dword(vk, "C:\\Windows\\System32\\lvp_icd.x86_64.json", 0);
    }
    reg_walk(1, "Software", 1, NULL);
    reg_walk(1, "Environment", 1, NULL);
    reg_walk(1, "Control Panel\\Desktop", 1, NULL);
}

int reg_resolve_hkey(u64 h)
{
    reg_init();

    u32 lo = (u32)h;
    if (lo >= HKEY_CLASSES_ROOT && lo <= 0x80000007u && (h == (u64)lo || h == (u64)(i64)(i32)lo)) {
        return (int)(lo - HKEY_CLASSES_ROOT);
    }

    if (h >= H_REG0 && !((h - H_REG0) & 3)) {
        u64 idx = (h - H_REG0) / 4;
        if (idx < MAX_REG_KEYS && s_reg_keys[idx].used) {
            return (int)idx;
        }
    }

    return -1;
}

static int reg_find_val(int key, const char *name)
{
    const char *want = name ? name : "";
    for (int i = 0; i < MAX_REG_VALS; i++) {
        if (s_reg_vals[i].used && s_reg_vals[i].key == key && !kstricmp(s_reg_vals[i].name, want)) {
            return i;
        }
    }
    return -1;
}

static u64 reg_open_key(u64 *a, int wide)
{
    char sub[256];

    int base = reg_resolve_hkey(a[0]);
    if (base < 0) {
        return ERROR_INVALID_HANDLE;
    }

    if (!a[4] || !uok(a[4], 8, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    sub[0] = 0;

    if (a[1] && ucopy(a[1], wide, sub, sizeof sub) < 0) {
        return ERROR_INVALID_PARAMETER;
    }

    int idx = reg_walk(base, sub, 0, NULL);
    if (idx < 0) {
        *(u64 *)a[4] = 0;
        return ERROR_FILE_NOT_FOUND;
    }

    *(u64 *)a[4] = H_REG0 + (u64)idx * 4;
    return 0;
}

u64 reg_create_key(u64 *a, int wide)
{
    char sub[256];

    int base = reg_resolve_hkey(a[0]), created = 0;
    if (base < 0) {
        return ERROR_INVALID_HANDLE;
    }

    if (!a[7] || !uok(a[7], 8, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    if (a[8] && !uok(a[8], 4, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    sub[0] = 0;

    if (a[1] && ucopy(a[1], wide, sub, sizeof sub) < 0) {
        return ERROR_INVALID_PARAMETER;
    }

    int idx = reg_walk(base, sub, 1, &created);
    if (idx < 0) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    *(u64 *)a[7] = H_REG0 + (u64)idx * 4;

    if (a[8]) {
        *(u32 *)a[8] = created ? REG_CREATED_NEW_KEY : REG_OPENED_EXISTING_KEY;
    }

    return 0;
}

static u64 reg_emit_val(const RegVal *v, u64 ptype, u64 pdata, u64 pcb, int wide)
{
    int is_str = (v->type == REG_SZ || v->type == REG_EXPAND_SZ);
    u32 need = (is_str && wide) ? v->size * 2u : v->size;

    if (ptype) {
        if (!uok(ptype, 4, 1)) {
            return ERROR_INVALID_PARAMETER;
        }

        *(u32 *)ptype = v->type;
    }

    if (!pdata) {
        if (pcb) {
            if (!uok(pcb, 4, 1)) {
                return ERROR_INVALID_PARAMETER;
            }

            *(u32 *)pcb = need;
        }

        return 0;
    }

    if (!pcb || !uok(pcb, 4, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    u32 have = *(const u32 *)pcb;
    *(u32 *)pcb = need;

    if (have < need) {
        return ERROR_MORE_DATA;
    }

    if (need && !uok(pdata, need, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    if (need) {
        if (is_str && wide) {
            uwrite_chars(pdata, (const char *)v->data, v->size, 1);
        } else {
            memcpy((void *)pdata, v->data, need);
        }
    }

    return 0;
}

static u64 reg_query_val(u64 *a, int wide)
{
    char name[REG_NAME_MAX];

    int key = reg_resolve_hkey(a[0]);
    if (key < 0) {
        return ERROR_INVALID_HANDLE;
    }

    name[0] = 0;

    if (a[1] && ucopy(a[1], wide, name, sizeof name) < 0) {
        return ERROR_INVALID_PARAMETER;
    }

    int vi = reg_find_val(key, name);
    if (vi < 0) {
        return ERROR_FILE_NOT_FOUND;
    }

    return reg_emit_val(&s_reg_vals[vi], a[3], a[4], a[5], wide);
}

static u64 reg_get_val(u64 *a, int wide) /* (hkey, subkey, val, flags, ptype, pdata, pcb) */
{
    char sub[256], name[REG_NAME_MAX];

    int key = reg_resolve_hkey(a[0]);
    if (key < 0) {
        return ERROR_INVALID_HANDLE;
    }

    if (a[1]) {
        if (ucopy(a[1], wide, sub, sizeof sub) < 0) {
            return ERROR_INVALID_PARAMETER;
        }

        if (sub[0]) {
            key = reg_walk(key, sub, 0, NULL);
            if (key < 0) {
                return ERROR_FILE_NOT_FOUND;
            }
        }
    }

    name[0] = 0;

    if (a[2] && ucopy(a[2], wide, name, sizeof name) < 0) {
        return ERROR_INVALID_PARAMETER;
    }

    int vi = reg_find_val(key, name);
    if (vi < 0) {
        return ERROR_FILE_NOT_FOUND;
    }

    u32 flags = (u32)a[3] & RRF_RT_ANY;
    if (flags && flags != RRF_RT_ANY) {
        u32 t = s_reg_vals[vi].type;
        u32 ok = 0;

        if (t == REG_SZ && (flags & RRF_RT_REG_SZ)) {
            ok = 1;
        } else if (t == REG_EXPAND_SZ && (flags & (RRF_RT_REG_EXPAND_SZ | RRF_RT_REG_SZ))) {
            ok = 1;
        } else if (t == REG_BINARY && (flags & RRF_RT_REG_BINARY)) {
            ok = 1;
        } else if (t == REG_DWORD && (flags & RRF_RT_REG_DWORD)) {
            ok = 1;
        } else if (t == REG_MULTI_SZ && (flags & RRF_RT_REG_MULTI_SZ)) {
            ok = 1;
        } else if (t == REG_QWORD && (flags & RRF_RT_REG_QWORD)) {
            ok = 1;
        }

        if (!ok) {
            return ERROR_UNSUPPORTED_TYPE;
        }
    }

    return reg_emit_val(&s_reg_vals[vi], a[4], a[5], a[6], wide);
}

u64 reg_set_val(u64 *a, int wide) /* (hKey, lpValueName, res, dwType, lpData, cbData) */
{
    char name[REG_NAME_MAX];
    int key = reg_resolve_hkey(a[0]);
    u32 type = (u32)a[3], cb = (u32)a[5];

    if (key < 0) {
        return ERROR_INVALID_HANDLE;
    }

    name[0] = 0;

    if (a[1] && ucopy(a[1], wide, name, sizeof name) < 0) {
        return ERROR_INVALID_PARAMETER;
    }

    if (cb && (!a[4] || !uok(a[4], cb, 0))) {
        return ERROR_INVALID_PARAMETER;
    }

    int vi = reg_find_val(key, name);
    if (vi < 0) {
        for (int i = 0; i < MAX_REG_VALS; i++) {
            if (!s_reg_vals[i].used) {
                vi = i;
                break;
            }
        }

        if (vi < 0) {
            kprintf("reg: value table full (MAX_REG_VALS=%d)\n", MAX_REG_VALS);
            return ERROR_NOT_ENOUGH_MEMORY;
        }
    }

    RegVal *v = &s_reg_vals[vi];
    v->used = 1;
    v->key = key;
    v->type = type;
    kstrlcpy(v->name, name, REG_NAME_MAX);

    if (wide && (type == REG_SZ || type == REG_EXPAND_SZ)) {
        u32 nch = cb / 2;
        if (nch >= REG_DATA_MAX) {
            nch = REG_DATA_MAX - 1;
        }

        u32 out = 0;
        for (u32 i = 0; i < nch; i++) {
            u16 c = ((const u16 *)a[4])[i];
            v->data[out++] = c < 0x100 ? (u8)c : (u8)'?';

            if (!c) {
                break;
            }
        }

        if (!out || v->data[out - 1] != 0) {
            v->data[out++] = 0;
        }

        v->size = out;
    } else if (type == REG_SZ || type == REG_EXPAND_SZ) {
        u32 n = cb < REG_DATA_MAX ? cb : REG_DATA_MAX - 1;
        if (n) {
            memcpy(v->data, (const void *)a[4], n);
        }

        if (!n || v->data[n - 1] != 0) {
            v->data[n++] = 0;
        }

        v->size = n;
    } else {
        u32 n = cb <= REG_DATA_MAX ? cb : REG_DATA_MAX;
        if (n) {
            memcpy(v->data, (const void *)a[4], n);
        }

        v->size = n;
    }

    return 0;
}

static u64 reg_del_val(u64 *a, int wide)
{
    char name[REG_NAME_MAX];

    int key = reg_resolve_hkey(a[0]);
    if (key < 0) {
        return ERROR_INVALID_HANDLE;
    }

    name[0] = 0;

    if (a[1] && ucopy(a[1], wide, name, sizeof name) < 0) {
        return ERROR_INVALID_PARAMETER;
    }

    int vi = reg_find_val(key, name);
    if (vi < 0) {
        return ERROR_FILE_NOT_FOUND;
    }

    s_reg_vals[vi].used = 0;
    return 0;
}

u64 reg_del_key(u64 *a, int wide)
{
    char sub[256];

    int base = reg_resolve_hkey(a[0]);
    if (base < 0) {
        return ERROR_INVALID_HANDLE;
    }

    if (!a[1] || ucopy(a[1], wide, sub, sizeof sub) < 0) {
        return ERROR_INVALID_PARAMETER;
    }

    int idx = reg_walk(base, sub, 0, NULL);
    if (idx < 8) {
        return ERROR_FILE_NOT_FOUND;
    }

    for (int i = 8; i < MAX_REG_KEYS; i++) {
        if (s_reg_keys[i].used && s_reg_keys[i].parent == idx) {
            return ERROR_ACCESS_DENIED;
        }
    }
    for (int i = 0; i < MAX_REG_VALS; i++) {
        if (s_reg_vals[i].used && s_reg_vals[i].key == idx) {
            s_reg_vals[i].used = 0;
        }
    }
    s_reg_keys[idx].used = 0;
    return 0;
}

static u64 reg_enum_key(u64 *a, int wide) /* (hKey, dwIndex, lpName, lpcchName, ...) */
{
    int key = reg_resolve_hkey(a[0]);
    u32 want = (u32)a[1], seen = 0;

    if (key < 0) {
        return ERROR_INVALID_HANDLE;
    }

    if (!a[3] || !uok(a[3], 4, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    for (int i = 8; i < MAX_REG_KEYS; i++) {
        if (!s_reg_keys[i].used || s_reg_keys[i].parent != key) {
            continue;
        }

        if (seen++ == want) {
            u32 len = (u32)kstrlen(s_reg_keys[i].name);

            u32 cap = *(const u32 *)a[3];
            if (cap < len + 1) {
                *(u32 *)a[3] = len;
                return ERROR_MORE_DATA;
            }

            if (!uok(a[2], ((u64)len + 1) << wide, 1)) {
                return ERROR_INVALID_PARAMETER;
            }

            uwrite_chars(a[2], s_reg_keys[i].name, (u64)len + 1, wide);
            *(u32 *)a[3] = len;
            return 0;
        }
    }
    return ERROR_NO_MORE_ITEMS;
}

static u64
reg_enum_val(u64 *a,
             int wide) /* (hKey, dwIndex, lpValName, lpcchValName, res, lpType, lpData, lpcbData) */
{
    int key = reg_resolve_hkey(a[0]);
    u32 want = (u32)a[1], seen = 0;

    if (key < 0) {
        return ERROR_INVALID_HANDLE;
    }

    if (!a[3] || !uok(a[3], 4, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    for (int i = 0; i < MAX_REG_VALS; i++) {
        if (!s_reg_vals[i].used || s_reg_vals[i].key != key) {
            continue;
        }

        if (seen++ == want) {
            u32 len = (u32)kstrlen(s_reg_vals[i].name);

            u32 cap = *(const u32 *)a[3];
            if (cap < len + 1) {
                *(u32 *)a[3] = len;
                return ERROR_MORE_DATA;
            }

            if (!uok(a[2], ((u64)len + 1) << wide, 1)) {
                return ERROR_INVALID_PARAMETER;
            }

            uwrite_chars(a[2], s_reg_vals[i].name, (u64)len + 1, wide);
            *(u32 *)a[3] = len;
            return reg_emit_val(&s_reg_vals[i], a[5], a[6], a[7], wide);
        }
    }
    return ERROR_NO_MORE_ITEMS;
}

static u64 reg_query_info(u64 *a, int wide)
{
    int key = reg_resolve_hkey(a[0]);
    if (key < 0) {
        return ERROR_INVALID_HANDLE;
    }

    u32 nsub = 0, max_sub = 0, nval = 0, max_vn = 0, max_vd = 0;
    for (int i = 8; i < MAX_REG_KEYS; i++) {
        if (!s_reg_keys[i].used || s_reg_keys[i].parent != key) {
            continue;
        }

        nsub++;

        u32 l = (u32)kstrlen(s_reg_keys[i].name);
        if (l > max_sub) {
            max_sub = l;
        }
    }
    for (int i = 0; i < MAX_REG_VALS; i++) {
        if (!s_reg_vals[i].used || s_reg_vals[i].key != key) {
            continue;
        }

        nval++;

        u32 l = (u32)kstrlen(s_reg_vals[i].name);
        if (l > max_vn) {
            max_vn = l;
        }

        int is_str = (s_reg_vals[i].type == REG_SZ || s_reg_vals[i].type == REG_EXPAND_SZ);

        u32 dsz = (is_str && wide) ? s_reg_vals[i].size * 2u : s_reg_vals[i].size;
        if (dsz > max_vd) {
            max_vd = dsz;
        }
    }

    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = 0;
    }

    if (a[4] && uok(a[4], 4, 1)) {
        *(u32 *)a[4] = nsub;
    }

    if (a[5] && uok(a[5], 4, 1)) {
        *(u32 *)a[5] = max_sub;
    }

    if (a[6] && uok(a[6], 4, 1)) {
        *(u32 *)a[6] = 0;
    }

    if (a[7] && uok(a[7], 4, 1)) {
        *(u32 *)a[7] = nval;
    }

    if (a[8] && uok(a[8], 4, 1)) {
        *(u32 *)a[8] = max_vn;
    }

    if (a[9] && uok(a[9], 4, 1)) {
        *(u32 *)a[9] = max_vd;
    }

    if (a[10] && uok(a[10], 4, 1)) {
        *(u32 *)a[10] = 0;
    }

    if (a[11] && uok(a[11], 8, 1)) {
        *(u64 *)a[11] = 0;
    }

    return 0;
}

u64 RegOpenKeyExA(u64 *a) { return reg_open_key(a, 0); }

u64 RegOpenKeyExW(u64 *a) { return reg_open_key(a, 1); }

u64 RegCreateKeyExA(u64 *a) { return reg_create_key(a, 0); }

u64 RegQueryValueExA(u64 *a) { return reg_query_val(a, 0); }

u64 RegQueryValueExW(u64 *a) { return reg_query_val(a, 1); }

u64 RegSetValueExA(u64 *a) { return reg_set_val(a, 0); }

u64 RegGetValueA(u64 *a) { return reg_get_val(a, 0); }

u64 RegGetValueW(u64 *a) { return reg_get_val(a, 1); }

u64 RegDeleteValueA(u64 *a) { return reg_del_val(a, 0); }

u64 RegDeleteValueW(u64 *a) { return reg_del_val(a, 1); }

u64 RegDeleteKeyA(u64 *a) { return reg_del_key(a, 0); }

u64 RegEnumKeyExA(u64 *a) { return reg_enum_key(a, 0); }

u64 RegEnumKeyExW(u64 *a) { return reg_enum_key(a, 1); }

u64 RegEnumKeyA(u64 *a) /* (hKey, dwIndex, lpName, cchName) */
{
    int key = reg_resolve_hkey(a[0]);
    u32 want = (u32)a[1], cap = (u32)a[3], seen = 0;

    if (key < 0) {
        return ERROR_INVALID_HANDLE;
    }

    for (int i = 8; i < MAX_REG_KEYS; i++) {
        if (!s_reg_keys[i].used || s_reg_keys[i].parent != key) {
            continue;
        }

        if (seen++ == want) {
            u32 len = (u32)kstrlen(s_reg_keys[i].name);
            if (cap < len + 1) {
                return ERROR_MORE_DATA;
            }

            if (!a[2] || !uok(a[2], (u64)len + 1, 1)) {
                return ERROR_INVALID_PARAMETER;
            }

            uwrite_chars(a[2], s_reg_keys[i].name, (u64)len + 1, 0);
            return 0;
        }
    }
    return ERROR_NO_MORE_ITEMS;
}

u64 RegEnumValueA(u64 *a) { return reg_enum_val(a, 0); }

u64 RegEnumValueW(u64 *a) { return reg_enum_val(a, 1); }

u64 RegQueryInfoKeyA(u64 *a) { return reg_query_info(a, 0); }

u64 RegQueryInfoKeyW(u64 *a) { return reg_query_info(a, 1); }

static void reg_purge_subtree(int key, int remove_self)
{
    for (int i = 8; i < MAX_REG_KEYS; i++) {
        if (s_reg_keys[i].used && s_reg_keys[i].parent == key) {
            reg_purge_subtree(i, 1);
        }
    }
    for (int i = 0; i < MAX_REG_VALS; i++) {
        if (s_reg_vals[i].used && s_reg_vals[i].key == key) {
            s_reg_vals[i].used = 0;
        }
    }

    if (remove_self && key >= 8) {
        s_reg_keys[key].used = 0;
    }
}

u64 RegDeleteTreeW(u64 *a) /* (hKey, lpSubKey) */
{
    char sub[256];

    int base = reg_resolve_hkey(a[0]);
    if (base < 0) {
        return ERROR_INVALID_HANDLE;
    }

    int idx = base;
    int remove_self = 0;

    if (a[1]) {
        if (ucopy(a[1], 1, sub, sizeof sub) < 0) {
            return ERROR_INVALID_PARAMETER;
        }

        if (sub[0]) {
            idx = reg_walk(base, sub, 0, NULL);
            if (idx < 8) {
                return ERROR_FILE_NOT_FOUND;
            }

            remove_self = 1;
        }
    }

    reg_purge_subtree(idx, remove_self);
    return 0;
}

u64 RegCloseKey(u64 *a)
{
    (void)a;
    return 0;
}

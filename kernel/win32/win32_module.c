/* win32_module.c -- kernel32.dll: modules, GetProcAddress, resources.
 */
#include "win32_int.h"

#define ERROR_MOD_NOT_FOUND           126
#define ERROR_PROC_NOT_FOUND          127
#define ERROR_RESOURCE_DATA_NOT_FOUND 1812
#define ERROR_RESOURCE_NAME_NOT_FOUND 1814
#define ERROR_RESOURCE_LANG_NOT_FOUND 1815

/* ------------------------------------------------------------ modules */

/* GetModuleHandle / LoadLibrary: built-in DLL, loaded module, or (if load)
   a DLL file on disk/ramdisk. Calls DllMain(DLL_PROCESS_ATTACH) for newly
   loaded DLLs. Aliases kernelbase.dll and api-ms-win-core-* to kernel32.dll. */
static u64 module_handle_ex(u64 p, int wide, int load, int no_init)
{
    char name[MAX_PATH], norm[MAX_NAME];
    int bi;
    Module *m;

    if (!uname(p, wide, name)) {
        return 0;
    }

    if (!pe_norm_dll(name, norm, sizeof norm)) {
        return fail(ERROR_MOD_NOT_FOUND);
    }

    bi = builtin_dll(norm);
    if (bi >= 0) {
        if (!pe_dll_disk_override(norm)) {
            return MODH_BASE + 0x10000ull * (u64)bi;
        }

        /* When an allowed real override DLL exists, treat it like a normal module so
           GetModuleHandle before LoadLibrary returns NULL instead of mixing stub + real handles. */
        int allow_ovr = (pe_find_mod(norm) != NULL);
        if (!allow_ovr) {
            img_begin();
            allow_ovr = pe_override_allowed(norm);
            img_end();
        }

        if (allow_ovr) {
            bi = -1;
        } else {
            return MODH_BASE + 0x10000ull * (u64)bi;
        }
    }

    if (!load) {
        kmutex_lock(&g_proc->loader_mtx);
        m = pe_find_mod(norm);
        u64 base = (m && m->ready) ? m->base : 0;
        kmutex_unlock(&g_proc->loader_mtx);
        return base ? base : fail(ERROR_MOD_NOT_FOUND);
    }

    char try_path[MAX_PATH + 8];
    int has_path = 0, has_dot = 0;
    for (const char *s = name; *s; s++) {
        if (*s == '\\' || *s == '/' || *s == ':') {
            has_path = 1;
            has_dot = 0;
        } else if (*s == '.') {
            has_dot = 1;
        }
    }
    const char *load_name = norm;

    if (has_path) {
        kstrlcpy(try_path, name, sizeof try_path);

        if (!has_dot) {
            kstrlcpy(try_path + kstrlen(try_path), ".dll", sizeof try_path - kstrlen(try_path));
        }

        load_name = try_path;
    }

    u8 to_init[MAX_MODULES];
    u32 n_to_init = 0;
    u64 ret_base = 0;
    img_begin(); /* one loader at a time; lets fs_find read the disk */

    m = pe_find_mod(norm);
    if (m && m->ready) {
        ret_base = m->base;

        if (!no_init && !m->inited) {
            u32 midx = (u32)(m - g_mods);
            for (u32 i = 0; i < g_ninit; i++) {
                u8 idx = g_init_order[i];
                if (g_mods[idx].ready && !g_mods[idx].inited) {
                    g_mods[idx].inited = 1;
                    to_init[n_to_init++] = idx;
                }

                if (idx == midx) {
                    break;
                }
            }

            if (!m->inited && midx < g_nmods) {
                m->inited = 1;
                to_init[n_to_init++] = (u8)midx;
            }
        }
    } else if (!m) {
        u32 prev_init = g_ninit;
        const char *resolved = NULL;

        /* Always prefer PetraOS's system vulkan-1.dll over app-bundled Khronos loaders,
           which call dxgi.dll!CreateDXGIFactory1 under their loader lock and deadlock
           re-entrantly when DXVK's dxgi.dll is active. */
        if (!kstricmp(norm, "vulkan-1.dll")) {
            const char *sys_vk = IS_WOW64 ? "C:\\PetraOS\\system\\SysWOW64\\vulkan-1.dll"
                                          : "C:\\PetraOS\\system\\vulkan-1.dll";
            if (fs_find(sys_vk)) {
                resolved = sys_vk;
            }
        }

        if (!resolved) {
            resolved = fs_find(load_name) ? load_name : (has_path && fs_find(norm) ? norm : NULL);
        }

        m = resolved ? pe_load_runtime(resolved) : NULL;
        if (m) {
            ret_base = m->base;

            if (!no_init) {
                for (u32 i = prev_init; i < g_ninit; i++) {
                    u8 idx = g_init_order[i];
                    if (g_mods[idx].ready && !g_mods[idx].inited) {
                        g_mods[idx].inited = 1;
                        to_init[n_to_init++] = idx;
                    }
                }
            }
        }
    }

    img_end();

    if (ret_base) {
        for (u32 i = 0; i < n_to_init; i++) {
            proc_tls_add_module(&g_mods[to_init[i]]);
        }
        for (u32 i = 0; i < n_to_init; i++) {
            const Module *dm = &g_mods[to_init[i]];
            if (dm->entry) {
                user_call(dm->entry, dm->base, 1, 0, 0);
            }
        }
        return ret_base;
    }

    return fail(ERROR_MOD_NOT_FOUND);
}

static u64 module_handle(u64 p, int wide, int load) { return module_handle_ex(p, wide, load, 0); }

/* LOAD_LIBRARY_AS_DATAFILE (0x2) | IMAGE_RESOURCE (0x20) | DATAFILE_EXCLUSIVE (0x40) */
#define LOAD_LIB_NO_INIT_MASK 0x62u

u64 GetModuleHandleA(u64 *a) { return a[0] ? module_handle(a[0], 0, 0) : g_mods[0].base; }

u64 GetModuleHandleW(u64 *a) { return a[0] ? module_handle(a[0], 1, 0) : g_mods[0].base; }

u64 LoadLibraryA(u64 *a) { return module_handle(a[0], 0, 1); }

u64 LoadLibraryW(u64 *a) { return module_handle(a[0], 1, 1); }

u64 LoadLibraryExA(u64 *a)
{
    return module_handle_ex(a[0], 0, 1, ((u32)a[2] & LOAD_LIB_NO_INIT_MASK) != 0);
}

u64 LoadLibraryExW(u64 *a)
{
    return module_handle_ex(a[0], 1, 1, ((u32)a[2] & LOAD_LIB_NO_INIT_MASK) != 0);
}

u64 FreeLibrary(u64 *a)
{
    (void)a;
    return 1;
} /* modules stay until exit */

/* DelayLoadFailureHook(pszDllName, pszProcName) */
u64 DelayLoadFailureHook(u64 *a)
{
    (void)a;
    return 0;
}

/* ResolveDelayLoadedAPI(ParentModuleBase, DelayloadDescriptor, FailureDllHook,
   FailureSystemHook, ThunkAddress, Flags) */
u64 ResolveDelayLoadedAPI(u64 *a)
{
    u64 base = a[0], pdesc = a[1], thunk = a[4];
    u32 desc[8];

    if (!base || !pdesc || !thunk) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(pdesc, sizeof desc, 0)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy(desc, (const void *)pdesc, sizeof desc);

    if (!desc[WIN_OFF(WinImageDelayloadDesc, dll_name_rva) / 4] ||
        !desc[WIN_OFF(WinImageDelayloadDesc, iat_rva) / 4] ||
        !desc[WIN_OFF(WinImageDelayloadDesc, int_rva) / 4]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 dll_va = base + desc[WIN_OFF(WinImageDelayloadDesc, dll_name_rva) / 4];
    u64 hmod_va = desc[WIN_OFF(WinImageDelayloadDesc, module_handle_rva) / 4]
                      ? base + desc[WIN_OFF(WinImageDelayloadDesc, module_handle_rva) / 4]
                      : 0;
    u64 iat_va = base + desc[WIN_OFF(WinImageDelayloadDesc, iat_rva) / 4];
    u64 int_va = base + desc[WIN_OFF(WinImageDelayloadDesc, int_rva) / 4];

    if (thunk < iat_va || ((thunk - iat_va) & 7)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 idx = (thunk - iat_va) / 8;

    u64 int_slot = int_va + idx * 8;
    if (!uok(int_slot, 8, 0)) {
        return fail(ERROR_NOACCESS);
    }

    u64 int_val = *(const u64 *)int_slot;
    if (!int_val) {
        return fail(ERROR_PROC_NOT_FOUND);
    }

    u64 hmod = 0;

    if (hmod_va && uok(hmod_va, 8, 0)) {
        hmod = *(const u64 *)hmod_va;
    }

    if (!hmod) {
        hmod = module_handle_ex(dll_va, 0, 1, 0);
        if (!hmod) {
            return 0;
        }

        if (hmod_va && uok(hmod_va, 8, 1)) {
            *(u64 *)hmod_va = hmod;
        }
    }

    u64 gp_args[2];
    gp_args[0] = hmod;

    if (int_val & IMAGE_ORDINAL_FLAG64) {
        gp_args[1] = int_val & 0xFFFFu;
    } else {
        u64 hn_va = base + (int_val & 0x7FFFFFFFull);
        if (!uok(hn_va, 3, 0)) {
            return fail(ERROR_NOACCESS);
        }

        gp_args[1] = hn_va + WIN_OFF(WinImageImportByName, name);
    }

    u64 addr = GetProcAddress(gp_args);
    if (!addr) {
        return 0;
    }

    if (uok(thunk, 8, 1)) {
        *(u64 *)thunk = addr;
    } else if (uok(thunk, 8, 0)) {
        u64 pg = thunk & ~(PAGE_SIZE - 1);
        u64 old_pte = vm_query(pg);

        if (vm_protect(pg, 1, PTE_W | PTE_NX)) {
            *(u64 *)thunk = addr;
            vm_protect(pg, 1, old_pte & (PTE_W | PTE_NX));
        }
    }

    return addr;
}

/* ----------------------------------------------------- PE .rsrc resources */

static int rsrc_dir_of(const Module *m, u32 *rva_out, u32 *sz_out)
{
    if (!m || m->size < sizeof(WinImageDosHeader) || !uok(m->base, sizeof(WinImageDosHeader), 0)) {
        return 0;
    }

    const u8 *img = (const u8 *)m->base;
    if (img[0] != 'M' || img[1] != 'Z') {
        return 0;
    }

    u64 lfa = *(const u32 *)(img + 0x3C);
    if (lfa > m->size || 26ull > m->size - lfa || !uok(m->base + lfa, 26, 0)) {
        return 0;
    }

    if (memcmp(img + lfa, "PE\0\0", 4) != 0) {
        return 0;
    }

    u16 magic = *(const u16 *)(img + lfa + WIN_OFF(WinImageNtHeaders64, optional_header));
    u32 rva = 0, sz = 0;

    if (magic == 0x020B) {
        u64 need = WIN_OFF(WinImageNtHeaders64, optional_header) + OPT64_FIXED + 3ull * 8ull;
        if (need > m->size - lfa || !uok(m->base + lfa, need, 0)) {
            return 0;
        }

        const OptHdr64 *oh =
            (const OptHdr64 *)(img + lfa + WIN_OFF(WinImageNtHeaders64, optional_header));
        if (oh->NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_RESOURCE) {
            return 0;
        }

        rva = oh->Dir[IMAGE_DIRECTORY_ENTRY_RESOURCE].rva;
        sz = oh->Dir[IMAGE_DIRECTORY_ENTRY_RESOURCE].size;
    } else if (magic == 0x010B) {
        u64 need = WIN_OFF(WinImageNtHeaders64, optional_header) + OPT32_FIXED + 3ull * 8ull;
        if (need > m->size - lfa || !uok(m->base + lfa, need, 0)) {
            return 0;
        }

        const OptHdr32 *oh =
            (const OptHdr32 *)(img + lfa + WIN_OFF(WinImageNtHeaders64, optional_header));
        if (oh->NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_RESOURCE) {
            return 0;
        }

        rva = oh->Dir[IMAGE_DIRECTORY_ENTRY_RESOURCE].rva;
        sz = oh->Dir[IMAGE_DIRECTORY_ENTRY_RESOURCE].size;
    } else {
        return 0;
    }

    if (!rva || sz < (u32)sizeof(WinImageResourceDir) || (u64)rva + sz > m->size) {
        return 0;
    }

    *rva_out = rva;
    *sz_out = sz;
    return 1;
}

/* Search one IMAGE_RESOURCE_DIRECTORY at rsrc_base + dir_off.
   If key_is_any is non-zero, prefers 0x0409 / 0x0009 else first entry.
   Returns 1 and sets *out_off and *out_isdir on match. */
static int rsrc_find_entry(u64 rsrc_base, u32 rsrc_sz, u32 dir_off, u64 key, int wide,
                           int key_is_any, u32 *out_off, int *out_isdir)
{
    if ((u64)dir_off + sizeof(WinImageResourceDir) > rsrc_sz ||
        !uok(rsrc_base + dir_off, sizeof(WinImageResourceDir), 0)) {
        return 0;
    }

    const u8 *dir = (const u8 *)(rsrc_base + dir_off);
    u32 n_named = *(const u16 *)(dir + 12);
    u32 n_id = *(const u16 *)(dir + 14);

    u64 total = (u64)n_named + n_id;
    if (total == 0 || total > 65536) {
        return 0;
    }

    if ((u64)dir_off + sizeof(WinImageResourceDir) + total * sizeof(WinImageResourceDirEntry) >
            rsrc_sz ||
        !uok(rsrc_base + dir_off + sizeof(WinImageResourceDir),
             total * sizeof(WinImageResourceDirEntry), 0)) {
        return 0;
    }

    const u32 *ents = (const u32 *)(dir + sizeof(WinImageResourceDir));

    if (key_is_any) {
        u32 best = 0;
        for (u32 i = 0; i < (u32)total; i++) {
            u32 nm = ents[i * 2];
            if (!(nm & IMAGE_RESOURCE_NAME_IS_STRING) && (nm & 0xFFFFu) == 0x0409u) {
                best = i;
                break;
            }

            if (!(nm & IMAGE_RESOURCE_NAME_IS_STRING) && (nm & 0xFFFFu) == 0x0009u) {
                best = i;
            }
        }
        u32 off = ents[best * 2 + 1];
        *out_isdir = (off & IMAGE_RESOURCE_DATA_IS_DIRECTORY) != 0;
        *out_off = off & ~IMAGE_RESOURCE_DATA_IS_DIRECTORY;
        return 1;
    }

    int by_id = (key >> 16) == 0;
    u32 want_id = (u32)(key & 0xFFFFu);
    char key_buf[128];

    if (!by_id) {
        i64 kn = ucopy(key, wide, key_buf, sizeof key_buf);
        if (kn < 0) {
            return 0;
        }

        if (key_buf[0] == '#' && key_buf[1] >= '0' && key_buf[1] <= '9') {
            u32 v = 0;
            int all_dig = 1;
            for (const char *s = key_buf + 1; *s; s++) {
                if (*s < '0' || *s > '9') {
                    all_dig = 0;
                    break;
                }

                v = v * 10 + (u32)(*s - '0');
            }

            if (all_dig) {
                by_id = 1;
                want_id = v;
            }
        }
    }

    if (by_id) {
        for (u32 i = n_named; i < (u32)total; i++) {
            u32 nm = ents[i * 2];
            if (!(nm & IMAGE_RESOURCE_NAME_IS_STRING) && (nm & 0xFFFFu) == want_id) {
                u32 off = ents[i * 2 + 1];
                *out_isdir = (off & IMAGE_RESOURCE_DATA_IS_DIRECTORY) != 0;
                *out_off = off & ~IMAGE_RESOURCE_DATA_IS_DIRECTORY;
                return 1;
            }
        }
        return 0;
    }

    usize klen = kstrlen(key_buf);
    for (u32 i = 0; i < n_named; i++) {
        u32 nm = ents[i * 2];
        if (!(nm & IMAGE_RESOURCE_NAME_IS_STRING)) {
            continue;
        }

        u32 soff = nm & ~IMAGE_RESOURCE_NAME_IS_STRING;
        if ((u64)soff + 2 > rsrc_sz || !uok(rsrc_base + soff, 2, 0)) {
            continue;
        }

        u32 slen = *(const u16 *)(rsrc_base + soff);
        if (slen != klen) {
            continue;
        }

        if ((u64)soff + 2 + (u64)slen * 2 > rsrc_sz ||
            !uok(rsrc_base + soff + 2, (u64)slen * 2, 0)) {
            continue;
        }

        const u16 *ws = (const u16 *)(rsrc_base + soff + 2);
        u32 j = 0;
        for (; j < slen; j++) {
            u32 c1 = ws[j], c2 = (u8)key_buf[j];
            if (c1 >= 'A' && c1 <= 'Z') {
                c1 += 32;
            }

            if (c2 >= 'A' && c2 <= 'Z') {
                c2 += 32;
            }

            if (c1 != c2) {
                break;
            }
        }

        if (j == slen) {
            u32 off = ents[i * 2 + 1];
            *out_isdir = (off & IMAGE_RESOURCE_DATA_IS_DIRECTORY) != 0;
            *out_off = off & ~IMAGE_RESOURCE_DATA_IS_DIRECTORY;
            return 1;
        }
    }
    return 0;
}

static u64 find_resource_impl(u64 hmod, u64 type, u64 name, u16 lang, int wide)
{
    const Module *m = hmod ? pe_mod_by_base(hmod) : &g_mods[0];
    u32 rva, rsz, off1, off2, off3;
    int isdir1, isdir2, isdir3;

    if (!rsrc_dir_of(m, &rva, &rsz)) {
        return fail(ERROR_RESOURCE_TYPE_NOT_FOUND);
    }

    u64 rbase = m->base + rva;
    if (!rsrc_find_entry(rbase, rsz, 0, type, wide, 0, &off1, &isdir1) || !isdir1) {
        return fail(ERROR_RESOURCE_TYPE_NOT_FOUND);
    }

    if (!rsrc_find_entry(rbase, rsz, off1, name, wide, 0, &off2, &isdir2) || !isdir2) {
        return fail(ERROR_RESOURCE_NAME_NOT_FOUND);
    }

    if (!rsrc_find_entry(rbase, rsz, off2, lang, 0, lang == 0, &off3, &isdir3) || isdir3) {
        return fail(ERROR_RESOURCE_LANG_NOT_FOUND);
    }

    if ((u64)off3 + sizeof(WinImageResourceDataEntry) > rsz ||
        !uok(rbase + off3, sizeof(WinImageResourceDataEntry), 0)) {
        return fail(ERROR_RESOURCE_DATA_NOT_FOUND);
    }

    return rbase + off3;
}

u64 FindResourceA(u64 *a) { return find_resource_impl(a[0], a[2], a[1], 0, 0); }

u64 FindResourceW(u64 *a) { return find_resource_impl(a[0], a[2], a[1], 0, 1); }

u64 FindResourceExA(u64 *a) { return find_resource_impl(a[0], a[1], a[2], (u16)a[3], 0); }

u64 FindResourceExW(u64 *a) { return find_resource_impl(a[0], a[1], a[2], (u16)a[3], 1); }

u64 LoadResource(u64 *a)
{
    u64 hrsrc = a[1];
    if (!hrsrc || !uok(hrsrc, sizeof(WinImageResourceDataEntry), 0)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    return hrsrc;
}

u64 LockResource(u64 *a)
{
    u64 hrsrc = a[0];

    const Module *m = pe_mod_at(hrsrc);
    if (!m || !uok(hrsrc, sizeof(WinImageResourceDataEntry), 0)) {
        return 0;
    }

    u32 drva = *(const u32 *)hrsrc;

    u32 dsz = *(const u32 *)(hrsrc + 4);
    if ((u64)drva + dsz > m->size) {
        return 0;
    }

    return m->base + drva;
}

u64 SizeofResource(u64 *a)
{
    u64 hrsrc = a[1];
    if (!hrsrc || !uok(hrsrc, sizeof(WinImageResourceDataEntry), 0)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    return *(const u32 *)(hrsrc + 4);
}

u64 FreeResource(u64 *a)
{
    (void)a;
    return 0;
}

u64 EnumResourceLanguagesA(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 EnumResourceLanguagesW(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

/* GetModuleHandleExA/W(dwFlags, lpModuleName, phModule) */
static u64 get_module_handle_ex(u64 *a, int wide)
{
    u32 flags = (u32)a[0];
    u64 h = 0;

    if (!uok(a[2], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)a[2] = 0;

    if (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        const Module *m = pe_mod_at(a[1]);
        if (m && m->ready) {
            h = m->base;
        } else if (a[1] >= THUNK_SYS && a[1] < THUNK_SYS + 16ull * (u64)g_nsyscalls) {
            u32 idx = (u32)((a[1] - THUNK_SYS) / 16ull);
            int g = 0;
            for (u32 n = 1; n <= idx; n++) {
                if (kstrcmp(g_syscalls[n].dll, g_syscalls[n - 1].dll)) {
                    g++;
                }
            }
            h = MODH_BASE + 0x10000ull * (u64)g;
        } else if (a[1] >= THUNK_BASE && a[1] < THUNK_END) {
            int bi = builtin_dll("kernel32.dll");
            if (bi >= 0) {
                h = MODH_BASE + 0x10000ull * (u64)bi;
            }
        } else {
            int bi = builtin_handle(a[1] & ~0xFFFFull, NULL);
            if (bi >= 0) {
                h = MODH_BASE + 0x10000ull * (u64)bi;
            }
        }

        if (!h) {
            return fail(ERROR_MOD_NOT_FOUND);
        }
    } else {
        h = a[1] ? module_handle(a[1], wide, 0) : g_mods[0].base;
        if (!h) {
            return 0;
        }
    }

    *(u64 *)a[2] = h;
    return 1;
}

u64 GetModuleHandleExA(u64 *a) { return get_module_handle_ex(a, 0); }

u64 GetModuleHandleExW(u64 *a) { return get_module_handle_ex(a, 1); }

/* GetModuleFileNameA/W(h, buf, size): full path of a loaded module, or
   C:\Windows\System32\<dll> for a built-in DLL handle. */
u64 get_mod_filename(u64 *a, int wide)
{
    const char *name = NULL;
    const Module *m = a[0] ? pe_mod_by_base(a[0]) : &g_mods[0];
    char path[VFS_PATH + MAX_NAME];
    u32 size = (u32)a[2], len;

    if (m) {
        if (m->path[0]) {
            kstrlcpy(path, m->path, sizeof path);
        } else {
            file32_exe_dir(path);
            kstrlcpy(path + kstrlen(path), m->name, MAX_NAME);
        }
    } else if (builtin_handle(a[0], &name) >= 0) {
        ksnprintf(path, sizeof path,
                  IS_WOW64 ? "C:\\Windows\\SysWOW64\\%s" : "C:\\Windows\\System32\\%s", name);
    } else {
        return fail(ERROR_MOD_NOT_FOUND);
    }

    len = (u32)kstrlen(path);

    if (!size) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    i64 c = copy_out_trunc(a[1], size, path, wide);
    if (c < 0) {
        return fail(ERROR_NOACCESS);
    }

    if ((u32)c < len) {
        set_err(ERROR_INSUFFICIENT_BUFFER);
        return size;
    }

    return len;
}

u64 GetModuleFileNameA(u64 *a) { return get_mod_filename(a, 0); }

u64 GetModuleFileNameW(u64 *a) { return get_mod_filename(a, 1); }

/* GetProcAddress(h, name or ordinal < 0x10000) */
u64 GetProcAddress(u64 *a)
{
    char fn[256];
    const char *bname = NULL;
    u64 h = a[0], p = a[1], addr = 0;
    int by_ord = IS_INTRESOURCE(p), bi;
    Module *m;

    if (!by_ord) {
        i64 n = ucopy(p, 0, fn, sizeof fn);
        if (n < 0) {
            return fail(n == -1 ? ERROR_NOACCESS : ERROR_PROC_NOT_FOUND);
        }
    }

    if ((bi = builtin_handle(h, &bname)) >= 0) {
        if (by_ord) {
            ksnprintf(fn, sizeof fn, "#%u", (u32)p);

            addr = builtin_fn(bi, fn);
            if (!addr && bname && pe_ntdll_fallback(bname)) {
                const char *ntdll_symbol = pe_ntdll_ordinal_name(bname, fn);
                if (ntdll_symbol) {
                    addr = pe_ntdll_export(ntdll_symbol);
                }
            }
        } else {
            addr = builtin_fn(bi, fn);
            if (!addr && bname && pe_ntdll_fallback(bname)) {
                addr = pe_ntdll_export(fn);
            }
        }
    } else if ((m = pe_mod_by_base(h)) != NULL && m->ready) {
        addr = pe_export(m, by_ord ? NULL : fn, (u32)p);
    }

    return addr ? addr : fail(ERROR_PROC_NOT_FOUND);
}

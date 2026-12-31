/* pe.c -- PE32+ loader (images, relocations, imports, exports) and the
   "peinfo" dump. Every PE file is untrusted: all offsets and RVAs are checked
   against the file size / SizeOfImage before use, in 64-bit arithmetic so
   that 32-bit fields cannot overflow. */
#include "file32.h"
#include "win_struct.h"

#define MAX_IMAGE_SIZE    0x40000000ull /* 1 GB                             */
#define MAX_SECTIONS      96
#define MAX_LOAD_DEPTH    16u    /* cap recursive pe_load nesting    */
#define MAX_IMPORT_DESCS  512u   /* max import descriptors per image */
#define MAX_IMPORT_THUNKS 65536u /* max import thunks per image      */
#define DUMP_MAX          4096   /* peinfo: max DLLs / functions / exports listed */

static char s_msg[128]; /* formatted error messages         */

static u16 rd16(const void *p) { return *(const u16 *)p; }
static u32 rd32(const void *p) { return *(const u32 *)p; }
static u64 rd64(const void *p) { return *(const u64 *)p; }
static u64 page_up(u64 x) { return (x + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1); }

void pe_reset(void)
{
    g_nmods = g_ninit = g_nunimpl = 0;
    g_img_next = IMAGE_AREA;
    g_proc->load_depth = 0;
    g_proc->ntls = 0;
    g_proc->exc_dispatcher = 0;
}

/* Load a runtime dependency (forwarder / ntdll fallback). Safe whether or not
   the caller already holds loader_mtx: if not, takes img_begin()/img_end()
   around fs_find + pe_load_runtime and initializes any newly loaded DLLs after
   releasing loader_mtx. */
static Module *pe_load_on_demand(const char *name)
{
    if (!g_proc) {
        return NULL;
    }

    int locked = 0;

    if (g_proc->loader_mtx.owner != g_thread) {
        img_begin();
        locked = 1;
    }

    Module *m = pe_find_mod(name);
    u8 to_init[MAX_MODULES];
    u32 n_to_init = 0;

    if (!m && fs_find(name)) {
        u32 prev_init = g_ninit;

        m = pe_load_runtime(name);
        if (m && locked) {
            for (u32 i = prev_init; i < g_ninit; i++) {
                u8 idx = g_init_order[i];
                if (g_mods[idx].ready && !g_mods[idx].inited) {
                    g_mods[idx].inited = 1;
                    to_init[n_to_init++] = idx;
                }
            }
        }
    }

    if (locked) {
        img_end();
        for (u32 i = 0; i < n_to_init; i++) {
            proc_tls_add_module(&g_mods[to_init[i]]);
        }
        for (u32 i = 0; i < n_to_init; i++) {
            const Module *dm = &g_mods[to_init[i]];
            if (dm->entry) {
                user_call(dm->entry, dm->base, DLL_PROCESS_ATTACH, 0, 0);
            }
        }
    }

    return m;
}

/* Built-in DLLs whose names the kernel does not implement are looked up in
   ntdll.dll: kernel32 (time, TLS, locks, PathCch), user32 (key and cursor
   state, rectangles, character classification), shlwapi (paths, text, HLS color),
   usp10, advapi32 (in-memory security descriptors and ACLs), comctl32 (window
   subclassing), dbghelp (ImageNtHeader), and wininet (InternetCrackUrl). */
int pe_ntdll_fallback(const char *dll)
{
    return !kstricmp(dll, "kernel32.dll") || !kstricmp(dll, "user32.dll") ||
           !kstricmp(dll, "shlwapi.dll") || !kstricmp(dll, "usp10.dll") ||
           !kstricmp(dll, "advapi32.dll") || !kstricmp(dll, "comctl32.dll") ||
           !kstricmp(dll, "dbghelp.dll") || !kstricmp(dll, "wininet.dll");
}

typedef struct NtdllOrdinalAlias {
    const char *dll;
    const char *ordinal_symbol;
    const char *ntdll_name;
} NtdllOrdinalAlias;

static const NtdllOrdinalAlias k_ntdll_ordinal_aliases[] = {
    {"comctl32.dll", "#410", "SetWindowSubclass"},
    {"comctl32.dll", "#411", "GetWindowSubclass"},
    {"comctl32.dll", "#412", "RemoveWindowSubclass"},
    {"comctl32.dll", "#413", "DefSubclassProc"},
};

/* Maps ordinal-only imports of built-in DLLs whose implementations live in ring-3
   ntdll.dll to their exported ntdll symbol names. */
const char *pe_ntdll_ordinal_name(const char *dll, const char *ordinal_symbol)
{
    if (!dll || !ordinal_symbol || ordinal_symbol[0] != '#') {
        return NULL;
    }

    usize count = sizeof k_ntdll_ordinal_aliases / sizeof k_ntdll_ordinal_aliases[0];
    for (usize i = 0; i < count; i++) {
        if (!kstricmp(dll, k_ntdll_ordinal_aliases[i].dll) &&
            !kstrcmp(ordinal_symbol, k_ntdll_ordinal_aliases[i].ordinal_symbol)) {
            return k_ntdll_ordinal_aliases[i].ntdll_name;
        }
    }

    return NULL;
}

/* Stub-only graphics built-in DLLs that may be overridden by real Ring-3 PE DLLs
   (e.g., DXVK dxgi.dll / d3d11.dll / d3d10core.dll / d3d9.dll / d3d8.dll, vkd3d
   d3d12.dll, or Mesa opengl32.dll) when present on the ramdisk or disk. */
int pe_dll_disk_override(const char *dll)
{
    return !kstricmp(dll, "dxgi.dll") || !kstricmp(dll, "d3d11.dll") ||
           !kstricmp(dll, "d3d10core.dll") || !kstricmp(dll, "d3d9.dll") ||
           !kstricmp(dll, "d3d8.dll") || !kstricmp(dll, "d3d12.dll") ||
           !kstricmp(dll, "opengl32.dll");
}

/* Returns 1 if an override DLL exists and is permitted for the current process.
   Privileged processes only accept immutable boot-ramdisk images, preventing
   writable-disk DLL hijacking of trusted system programs. */
int pe_override_allowed(const char *norm)
{
    if (!pe_dll_disk_override(norm)) {
        return 0;
    }

    const BootFile *f = fs_find(norm);
    if (!f) {
        return 0;
    }

    if (f->size >= 0x44 && f->data[0] == 'M' && f->data[1] == 'Z') {
        u64 pe = rd32(f->data + 0x3C);
        if (pe + 6 <= f->size) { /* 64-bit sum: e_lfanew is untrusted */
            u16 mach = rd16(f->data + pe + 4);
            if (IS_WOW64 ? (mach != 0x014Cu) : (mach != 0x8664u)) {
                return 0;
            }
        }
    }

    if (g_proc && (g_proc->trust_caps != 0 || proc_is_privileged_exe(g_proc->name))) {
        return vfs_is_ramdisk_img(f);
    }

    return 1;
}

u64 pe_ntdll_export(const char *name)
{
    Module *m = pe_find_mod("ntdll.dll");
    if (!m || (!m->ready && (!g_proc || g_proc->loader_mtx.owner != g_thread))) {
        m = pe_load_on_demand("ntdll.dll");
    }

    if (!m || (!m->ready && (!g_proc || g_proc->loader_mtx.owner != g_thread))) {
        return 0;
    }

    return pe_export(m, name, 0);
}

int pe_va_ok(u64 va, u64 len, int image)
{
    if (IS_WOW64) {
        if (va < WOW64_USER_MIN || va > WOW64_USER_MAX || len > WOW64_USER_MAX - va) {
            return 0;
        }

        u64 end = va + len;

        if (image) {
            return end <= WOW64_IMAGE_AREA;
        }

        if (va < WOW64_VALLOC_BASE && end > WOW64_IMAGE_AREA) {
            return 0;
        }

        return end <= WOW64_VALLOC_END;
    }

    if (va < USER_MIN || va > USER_MAX || len > USER_MAX - va) {
        return 0;
    }

    u64 end = va + len;
    if (va < (image ? VALLOC_END : VALLOC_BASE) && end > IMAGE_AREA) {
        return 0;
    }

    return end <= STACK_TOP - STACK_MAX; /* stack, MODH, INFO, thunks above  */
}

#define HAS_PREFIX(s, pfx) (!kstrnicmp((s), (pfx), sizeof(pfx) - 1))

const char *pe_dll_alias(const char *name)
{
    if (HAS_PREFIX(name, "api-ms-win-crt-")) {
        return "ucrtbase.dll";
    }

    if (!kstricmp(name, "vcruntime140_1.dll")) {
        char found[VFS_PATH];

        if (vfs_search_file("vcruntime140_1.dll", found)) {
            return name;
        }

        return "vcruntime140.dll";
    }

    if (!kstricmp(name, "msvcr100.dll") || !kstricmp(name, "msvcr110.dll") ||
        !kstricmp(name, "msvcr120.dll") || !kstricmp(name, "msvcr110_clr0400.dll")) {
        char found[VFS_PATH];

        if (vfs_search_file(name, found)) {
            return name;
        }

        return "msvcrt.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-core-winrt-")) {
        return "combase.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-core-com-")) {
        return "ole32.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-core-registry-")) {
        return "advapi32.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-core-shlwapi-")) {
        return "shlwapi.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-core-version-")) {
        return "version.dll";
    }

    if (!kstricmp(name, "kernelbase.dll") || HAS_PREFIX(name, "api-ms-win-core-") ||
        HAS_PREFIX(name, "api-ms-win-base-util-") || HAS_PREFIX(name, "ext-ms-win-kernel32-")) {
        return "kernel32.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-security-") || HAS_PREFIX(name, "api-ms-win-eventing-") ||
        HAS_PREFIX(name, "api-ms-win-service-") ||
        HAS_PREFIX(name, "api-ms-win-downlevel-advapi32-")) {
        return "advapi32.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-shcore-") || HAS_PREFIX(name, "api-ms-win-shell-") ||
        HAS_PREFIX(name, "ext-ms-win-shell-")) {
        return "shell32.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-downlevel-shlwapi-")) {
        return "shlwapi.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-downlevel-ole32-")) {
        return "ole32.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-downlevel-version-")) {
        return "version.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-downlevel-user32-") ||
        HAS_PREFIX(name, "ext-ms-win-ntuser-")) {
        return "user32.dll";
    }

    if (!kstricmp(name, "mswsock.dll")) {
        return "ws2_32.dll";
    }

    if (!kstricmp(name, "bcrypt.dll")) {
        return "bcryptprimitives.dll";
    }

    if (!kstricmp(name, "sspicli.dll")) {
        return "secur32.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-power-")) {
        return "powrprof.dll";
    }

    if (HAS_PREFIX(name, "api-ms-win-devices-query-")) {
        return "cfgmgr32.dll";
    }

    return name;
}

int pe_norm_dll(const char *in, char *out, usize cap)
{
    const char *b = in;
    int dot = 0;
    for (const char *s = in; *s; s++) {
        if (*s == '\\' || *s == '/' || *s == ':') {
            b = s + 1;
        }
    }
    for (const char *s = b; *s; s++) {
        if (*s == '.') {
            dot = 1;
        }
    }

    usize n = kstrlen(b);
    if (!n || n + (dot ? 0 : 4) >= cap) {
        return 0;
    }

    memcpy(out, b, n);

    if (!dot) {
        memcpy(out + n, ".dll", 4);
        n += 4;
    }

    out[n] = 0;

    const char *alias = pe_dll_alias(out);
    if (alias != out) {
        if (kstrlen(alias) >= cap) {
            return 0;
        }

        kstrlcpy(out, alias, cap);
    }

    return 1;
}

Module *pe_find_mod(const char *name)
{
    for (u32 i = 0; i < g_nmods; i++) {
        if (!kstricmp(g_mods[i].name, name)) {
            return &g_mods[i];
        }
    }
    return NULL;
}

Module *pe_mod_by_base(u64 base)
{
    for (u32 i = 0; i < g_nmods; i++) {
        if (g_mods[i].base == base) {
            return &g_mods[i];
        }
    }
    return NULL;
}

Module *pe_mod_at(u64 addr)
{
    for (u32 i = 0; i < g_nmods; i++) {
        if (addr >= g_mods[i].base && addr - g_mods[i].base < g_mods[i].size) {
            return &g_mods[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ headers */

typedef struct PeFile {
    const u8 *d;
    u64 fsz;
    const FileHdr *fh;   /* set once the PE signature is ok  */
    const DataDir *dirs; /* optional header data directories */
    const SecHdr *sec;
    int is_pe32; /* 1 = PE32 (i386), 0 = PE32+ (x64) */
    u64 image_base;
    u64 stack_reserve;
    u32 entry_rva;
    u32 section_align;
    u32 size_of_image;
    u32 size_of_headers;
    u16 subsystem;
    u32 nsec, ndirs;
} PeFile;

static const char *machine_name(u16 m)
{
    switch (m) {
    case 0x8664: return "x64";
    case 0x014C: return "i386";
    case 0xAA64: return "ARM64";
    case 0x01C4: return "ARM";
    case 0x0200: return "IA-64";
    }
    return "unknown";
}

static int in_file(u64 off, u64 len, u64 fsz) { return off <= fsz && len <= fsz - off; }

/* Validate DOS/PE/optional headers and the section table against the file.
   Accepts both PE32+ (x64) and PE32 (i386). Returns NULL or a reason. */
static const char *pe_parse(const u8 *d, u64 fsz, PeFile *p)
{
    memset(p, 0, sizeof *p);
    p->d = d;
    p->fsz = fsz;

    if (fsz < sizeof(WinImageDosHeader) || d[0] != 'M' || d[1] != 'Z') {
        return "not a PE file (no MZ header)";
    }

    u64 lfa = rd32(d + 0x3C);
    if (!in_file(lfa, 24, fsz) || memcmp(d + lfa, "PE\0\0", 4)) {
        return "not a PE file (no PE signature)";
    }

    p->fh = (const FileHdr *)(d + lfa + 4);

    u64 opt = lfa + 24, osz = p->fh->SizeOfOptionalHeader;
    if (osz < 2 || !in_file(opt, osz, fsz)) {
        return "missing or truncated optional header";
    }

    u16 magic = rd16(d + opt);
    if (p->fh->Machine == 0x014C && magic == 0x10B) {
        if (osz < OPT32_FIXED) {
            return "truncated PE32 optional header";
        }

        const OptHdr32 *oh = (const OptHdr32 *)(d + opt);
        p->is_pe32 = 1;
        p->image_base = oh->ImageBase;
        p->stack_reserve = oh->SizeOfStackReserve;
        p->entry_rva = oh->AddressOfEntryPoint;
        p->section_align = oh->SectionAlignment;
        p->size_of_image = oh->SizeOfImage;
        p->size_of_headers = oh->SizeOfHeaders;
        p->subsystem = oh->Subsystem;
        p->dirs = oh->Dir;

        p->ndirs = oh->NumberOfRvaAndSizes;
        if (p->ndirs > IMAGE_NUMBEROF_DIRECTORY_ENTRIES) {
            p->ndirs = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
        }

        if (p->ndirs > (osz - OPT32_FIXED) / 8) {
            p->ndirs = (u32)((osz - OPT32_FIXED) / 8);
        }
    } else if (p->fh->Machine == 0x8664 && magic == 0x20B) {
        if (osz < OPT64_FIXED) {
            return "truncated PE32+ optional header";
        }

        const OptHdr64 *oh = (const OptHdr64 *)(d + opt);
        p->is_pe32 = 0;
        p->image_base = oh->ImageBase;
        p->stack_reserve = oh->SizeOfStackReserve;
        p->entry_rva = oh->AddressOfEntryPoint;
        p->section_align = oh->SectionAlignment;
        p->size_of_image = oh->SizeOfImage;
        p->size_of_headers = oh->SizeOfHeaders;
        p->subsystem = oh->Subsystem;
        p->dirs = oh->Dir;

        p->ndirs = oh->NumberOfRvaAndSizes;
        if (p->ndirs > IMAGE_NUMBEROF_DIRECTORY_ENTRIES) {
            p->ndirs = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
        }

        if (p->ndirs > (osz - OPT64_FIXED) / 8) {
            p->ndirs = (u32)((osz - OPT64_FIXED) / 8);
        }
    } else {
        ksnprintf(s_msg, sizeof s_msg, "machine type 0x%X (%s) magic 0x%X is not supported",
                  p->fh->Machine, machine_name(p->fh->Machine), magic);
        return s_msg;
    }

    p->nsec = p->fh->NumberOfSections;
    if (p->nsec > MAX_SECTIONS ||
        !in_file(opt + osz, (u64)IMAGE_SIZEOF_SECTION_HEADER * p->nsec, fsz)) {
        p->dirs = NULL;
        return "bad section table";
    }

    p->sec = (const SecHdr *)(d + opt + osz);
    return NULL;
}

static void pe_dir(const PeFile *p, u32 i, u32 *rva, u32 *size)
{
    *rva = *size = 0;

    if (i < p->ndirs && p->dirs && p->dirs[i].rva) {
        *rva = p->dirs[i].rva;
        *size = p->dirs[i].size;
    }
}

int pe_is_pe32(const char *filename)
{
    const BootFile *f = fs_find(filename);
    PeFile p;

    if (!f || pe_parse(f->data, f->size, &p)) {
        return 0;
    }

    return p.is_pe32 && !(p.fh->Characteristics & IMAGE_FILE_DLL);
}

/* Number of bytes actually loaded for a section (copied from the file). */
static u64 sec_copy(const SecHdr *s)
{
    if (!s->VirtualSize || s->SizeOfRawData < s->VirtualSize) {
        return s->SizeOfRawData;
    }

    return s->VirtualSize;
}

/* Virtual extent of a section in the image. */
static u64 sec_extent(const SecHdr *s)
{
    return s->VirtualSize ? s->VirtualSize : s->SizeOfRawData;
}

/* --------------------------------------------- image-relative access */

/* Copy the NUL-terminated string at rva of a mapped image into out[cap].
   0 if it leaves the image or does not fit. */
static int img_str(const Module *m, u64 rva, char *out, usize cap)
{
    const u8 *img = (const u8 *)m->base;
    for (usize i = 0; i < cap; i++) {
        if (rva + i >= m->size) {
            return 0;
        }

        out[i] = (char)img[rva + i];
        if (!out[i]) {
            return 1;
        }
    }
    return 0;
}

static int img_strcmp(const Module *m, u64 rva, const char *s)
{
    const u8 *img = (const u8 *)m->base;
    for (u64 i = 0;; i++) {
        u8 a = (rva + i < m->size) ? img[rva + i] : 0;

        u8 b = (u8)s[i];
        if (a != b) {
            return (int)a - (int)b;
        }

        if (!a) {
            return 0;
        }
    }
}

static u64 pe_export_depth(const Module *m, const char *name, u32 ordinal, int depth)
{
    if (!m || !m->exp_rva || depth >= 8) {
        return 0;
    }

    const u8 *img = (const u8 *)m->base, *ed = img + m->exp_rva; /* 40 bytes validated */
    u64 sz = m->size, idx = 0;
    u32 obase = rd32(ed + 16), nfun = rd32(ed + 20), nnam = rd32(ed + 24);
    u64 afun = rd32(ed + 28), anam = rd32(ed + 32), aord = rd32(ed + 36);

    if (name) {
        if (!nnam || anam + 4ull * nnam > sz || aord + 2ull * nnam > sz) {
            return 0;
        }

        u32 lo = 0, hi = nnam;
        int found = 0;
        while (lo < hi) {
            u32 mid = lo + (hi - lo) / 2;

            int c = img_strcmp(m, rd32(img + anam + 4ull * mid), name);
            if (c == 0) {
                idx = rd16(img + aord + 2ull * mid);
                found = 1;
                break;
            }

            if (c < 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }

        if (!found) {
            return 0;
        }
    } else {
        if (ordinal < obase) {
            return 0;
        }

        idx = ordinal - obase;
    }

    if (idx >= nfun || afun + 4 * idx + 4 > sz) {
        return 0;
    }

    u32 rva = rd32(img + afun + 4 * idx);
    if (!rva || rva >= sz) {
        return 0;
    }

    if (rva >= m->exp_rva && rva - m->exp_rva < m->exp_size) {
        char fwd[256], target_dll[96], norm[96];

        if (!img_str(m, rva, fwd, sizeof fwd)) {
            return 0;
        }

        const char *dot = NULL;
        for (const char *s = fwd; *s; s++) {
            if (*s == '.') {
                dot = s;
            }
        }

        if (!dot || dot == fwd || !dot[1]) {
            return 0;
        }

        usize dlen = (usize)(dot - fwd);
        if (dlen >= sizeof target_dll) {
            return 0;
        }

        memcpy(target_dll, fwd, dlen);
        target_dll[dlen] = 0;

        if (!pe_norm_dll(target_dll, norm, sizeof norm)) {
            return 0;
        }

        const char *sym = dot + 1;

        int bi = builtin_dll(norm);
        if (bi >= 0 && (pe_find_mod(norm) || pe_override_allowed(norm))) {
            bi = -1;
        }

        if (bi >= 0) {
            u64 addr = builtin_fn(bi, sym);
            if (!addr && pe_ntdll_fallback(norm)) {
                const char *ntdll_symbol = (sym[0] == '#') ? pe_ntdll_ordinal_name(norm, sym) : sym;

                if (ntdll_symbol) {
                    Module *ntdll_module = pe_find_mod("ntdll.dll");
                    if (!ntdll_module || (!ntdll_module->ready &&
                                          (!g_proc || g_proc->loader_mtx.owner != g_thread))) {
                        ntdll_module = pe_load_on_demand("ntdll.dll");
                    }

                    if (ntdll_module) {
                        addr = pe_export_depth(ntdll_module, ntdll_symbol, 0, depth + 1);
                    }
                }
            }

            return addr;
        }

        Module *tm = pe_find_mod(norm);
        if (!tm || (!tm->ready && (!g_proc || g_proc->loader_mtx.owner != g_thread))) {
            tm = pe_load_on_demand(norm);
        }

        if (tm) {
            if (sym[0] == '#') {
                u32 ord = 0;

                const char *p = sym + 1;
                if (!*p) {
                    return 0;
                }

                for (; *p; p++) {
                    if (*p < '0' || *p > '9') {
                        return 0;
                    }

                    ord = ord * 10u + (u32)(*p - '0');
                    if (ord > 0xFFFFu) {
                        return 0;
                    }
                }
                return pe_export_depth(tm, NULL, ord, depth + 1);
            }

            return pe_export_depth(tm, sym, 0, depth + 1);
        }

        return sym[0] != '#' ? builtin_fn(-1, sym) : 0;
    }

    return m->base + rva;
}

u64 pe_export(const Module *m, const char *name, u32 ordinal)
{
    return pe_export_depth(m, name, ordinal, 0);
}

/* ----------------------------------------------------------- loading */

static Module *load_fail(const char *name, const char *why)
{
    kprintf("*** cannot load %s: %s\n", name, why);
    return NULL;
}

static int bind_fail(const char *name, const char *why)
{
    load_fail(name, why);
    return 0;
}

/* Apply DIR64 (PE32+) or HIGHLOW (PE32) relocations. The block data lives in the mapped image. */
static const char *relocate(const Module *m, u64 rva, u64 size, u64 delta, int is_pe32)
{
    u8 *img = (u8 *)m->base;
    u64 off = rva, end = rva + size;

    if (end > m->size) {
        return "bad relocation directory";
    }

    u32 blocks = 0;
    while (end - off >= IMAGE_SIZEOF_BASE_RELOCATION) {
        u64 page = rd32(img + off), bsz = rd32(img + off + 4);

        if (bsz < IMAGE_SIZEOF_BASE_RELOCATION || bsz > end - off) {
            return "bad relocation block";
        }

        for (u64 i = off + IMAGE_SIZEOF_BASE_RELOCATION; i + 2 <= off + bsz; i += 2) {
            u16 e = rd16(img + i);
            u64 t = page + (e & 0xFFF);

            u32 typ = e >> 12;
            if (typ == IMAGE_REL_BASED_ABSOLUTE) {
                continue;
            }

            if (is_pe32) {
                if (typ == IMAGE_REL_BASED_HIGHLOW) {
                    if (t + 4 > m->size) {
                        return "relocation outside the image";
                    }

                    *(u32 *)(img + t) += (u32)delta;
                    continue;
                }
            } else if (typ == IMAGE_REL_BASED_DIR64) {
                if (t + 8 > m->size) {
                    return "relocation outside the image";
                }

                *(u64 *)(img + t) += delta;
                continue;
            }

            ksnprintf(s_msg, sizeof s_msg, "unsupported relocation type %u", typ);
            return s_msg;
        }
        off += bsz;

        if ((++blocks & 63u) == 0 && this_cpu()->need_resched) {
            sched_yield();
        }
    }
    return NULL;
}

/* Bind an IAT slot that nothing implements to a fresh "unimplemented" thunk.
   Names are copied: the image is user memory. 0 if the table is full. */
static u64 unimpl_thunk(const char *dll, const char *fn)
{
    u32 k;
    for (k = 0; k < g_nunimpl; k++) {
        if (!kstricmp(g_unimpl[k].dll, dll) && !kstrcmp(g_unimpl[k].fn, fn)) {
            return UNIMPL_THUNK(k);
        }
    }

    if (g_nunimpl >= MAX_UNIMPL) {
        return 0;
    }

    kstrlcpy(g_unimpl[k].dll, dll, sizeof g_unimpl[k].dll);
    kstrlcpy(g_unimpl[k].fn, fn, sizeof g_unimpl[k].fn);
    g_nunimpl++;
    return UNIMPL_THUNK(k);
}

static Module *pe_load_ex(const char *name, int as_exe, int strict);

static u64 bind_ntdll_export(Module **ntdll_module, const char *symbol)
{
    if (!symbol) {
        return 0;
    }

    if (!*ntdll_module) {
        *ntdll_module = pe_find_mod("ntdll.dll");
        if (!*ntdll_module && fs_find("ntdll.dll")) {
            *ntdll_module = pe_load_runtime("ntdll.dll");
        }
    }

    return *ntdll_module ? pe_export(*ntdll_module, symbol, 0) : 0;
}

static int bind_imports(Module *m, u64 irva, int strict, int is_pe32)
{
    char fn[256];
    u8 *img = (u8 *)m->base;
    u32 ndesc = 0, nthunks = 0;
    u64 step = is_pe32 ? 4ull : 8ull;

    if (!irva) {
        return 1;
    }

    for (u64 d = irva;; d += sizeof(WinImageImportDesc)) {
        char dll[MAX_NAME], norm[MAX_NAME];

        if (d + sizeof(WinImageImportDesc) > m->size) {
            return bind_fail(m->name, "bad import directory");
        }

        u64 oft = rd32(img + d), name = rd32(img + d + WIN_OFF(WinImageImportDesc, name)),
            ft = rd32(img + d + WIN_OFF(WinImageImportDesc, first_thunk));

        if (!name) {
            return 1;
        }

        if (++ndesc > MAX_IMPORT_DESCS) {
            return bind_fail(m->name, "too many import descriptors");
        }

        if (!img_str(m, name, dll, sizeof dll) || !pe_norm_dll(dll, norm, sizeof norm)) {
            return bind_fail(m->name, "bad imported DLL name");
        }

        if (!ft) {
            return bind_fail(m->name, "bad import descriptor");
        }

        /* (1) built-in (unless an allowed real override DLL exists), (2) loaded/file, (3) any
         * built-in */
        int bi = builtin_dll(norm);
        Module *dm = NULL;

        if (bi >= 0 && pe_dll_disk_override(norm)) {
            dm = pe_find_mod(norm);
            if (dm) {
                bi = -1;
            } else if (pe_override_allowed(norm)) {
                dm = pe_load_ex(norm, 0, 0);
                if (dm) {
                    bi = -1;
                } else {
                    kprintf("pe: %s override load failed; falling back to built-in stubs\n", norm);
                }
            }
        }

        int ntdll_fb = (bi >= 0 && pe_ntdll_fallback(norm));
        Module *ntdll_mod = NULL;

        if (bi < 0 && !dm) {
            dm = pe_find_mod(norm);
            if (!dm) {
                const char *dep_name = norm;

                if (!kstricmp(norm, "vulkan-1.dll")) {
                    const char *sys_vk = is_pe32 ? "C:\\PetraOS\\system\\SysWOW64\\vulkan-1.dll"
                                                 : "C:\\PetraOS\\system\\vulkan-1.dll";
                    if (fs_find(sys_vk)) {
                        dep_name = sys_vk;
                    }
                }

                if (fs_find(dep_name) && !(dm = pe_load_ex(dep_name, 0, strict))) {
                    return 0;
                }
            }
        }

        u64 lt = oft ? oft : ft;
        for (u64 i = 0;; i++) {
            u64 lo = lt + step * i, io = ft + step * i, e, addr = 0;
            if (lo + step > m->size || io + step > m->size) {
                return bind_fail(m->name, "bad import thunk table");
            }

            e = is_pe32 ? (u64)rd32(img + lo) : rd64(img + lo);
            if (!e) {
                break;
            }

            if (++nthunks > MAX_IMPORT_THUNKS) {
                return bind_fail(m->name, "too many import thunks");
            }

            if ((nthunks & 63u) == 0) {
                if (this_cpu()->need_resched) {
                    sched_yield();
                } else if ((nthunks & 255u) == 0) {
                    sched_yield_other();
                }
            }

            int by_ord =
                is_pe32 ? ((e & IMAGE_ORDINAL_FLAG32) != 0) : ((e & IMAGE_ORDINAL_FLAG64) != 0);
            if (by_ord) {
                ksnprintf(fn, sizeof fn, "#%u", (u32)(e & 0xFFFF));

                addr = bi >= 0 ? builtin_fn(bi, fn)
                       : dm    ? pe_export(dm, NULL, (u32)(e & 0xFFFF))
                               : 0;
                if (!addr && ntdll_fb) {
                    const char *ntdll_symbol = pe_ntdll_ordinal_name(norm, fn);
                    addr = bind_ntdll_export(&ntdll_mod, ntdll_symbol);
                }
            } else {
                if (!img_str(m, (e & 0x7FFFFFFF) + 2, fn, sizeof fn)) {
                    return bind_fail(m->name, "bad or too long import name");
                }

                addr = bi >= 0 ? builtin_fn(bi, fn)
                       : dm    ? pe_export(dm, fn, 0)
                               : builtin_fn(-1, fn);
                if (!addr && ntdll_fb) {
                    addr = bind_ntdll_export(&ntdll_mod, fn);
                }
            }

            if (!addr && g_proc && g_proc->trust_caps == 0 &&
                !proc_is_privileged_exe(g_proc->name) && !by_ord && !is_pe32) {
                /* Optional user-compiled compatibility shim: C:\PetraOS\shims\<dll_stem>_shim.dll.
                   Restricted strictly to untrusted (non-privileged) processes; loading a disk
                   shim also marks tainted_code = 1 inside pe_load_ex(). */
                usize nlen = kstrlen(norm);

                int is_shim = (nlen >= 9 && kstricmp(norm + nlen - 9, "_shim.dll") == 0);
                if (!is_shim && nlen > 4 && kstricmp(norm + nlen - 4, ".dll") == 0) {
                    char stem[MAX_NAME], shim_name[MAX_NAME], shim_path[VFS_PATH];

                    usize slen = nlen - 4;
                    if (slen < sizeof stem) {
                        memcpy(stem, norm, slen);
                        stem[slen] = 0;
                        ksnprintf(shim_name, sizeof shim_name, "%s_shim.dll", stem);
                        ksnprintf(shim_path, sizeof shim_path, "C:\\PetraOS\\shims\\%s", shim_name);

                        Module *sm = pe_find_mod(shim_name);
                        if (!sm && fs_find(shim_path)) {
                            sm = pe_load_ex(shim_path, 0, 0);
                        }

                        if (sm && sm->ready) {
                            addr = pe_export(sm, fn, 0);
                        }
                    }
                }
            }

            if (!addr && strict && bi < 0 && !dm) {
                ksnprintf(s_msg, sizeof s_msg, "missing imported DLL %s", dll);
                return bind_fail(m->name, s_msg);
            }

            if (!addr && !(addr = unimpl_thunk(dll, fn))) {
                return bind_fail(m->name, "too many unresolved imports");
            }

            if (is_pe32) {
                *(u32 *)(img + io) = (u32)addr;
            } else {
                *(u64 *)(img + io) = addr;
            }
        }
    }
}

static int protect(const Module *m, const PeFile *p)
{
    u64 npages = page_up(m->size) / PAGE_SIZE;

    /* Sections sharing pages cannot get separate protections: keep RWX. */
    if (p->section_align < PAGE_SIZE) {
        return vm_protect(m->base, npages, PTE_W);
    }

    if (!vm_protect(m->base, npages, PTE_NX)) {
        return 0; /* headers, gaps: R */
    }

    for (u32 i = 0; i < p->nsec; i++) {
        const SecHdr *s = &p->sec[i];
        u64 lo = s->VirtualAddress & ~(PAGE_SIZE - 1),
            hi = page_up(s->VirtualAddress + sec_extent(s));
        u64 fl = 0;

        if (!sec_extent(s)) {
            continue;
        }

        if (s->Characteristics & IMAGE_SCN_MEM_WRITE) {
            fl |= PTE_W;
        }

        if (!(s->Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE))) {
            fl |= PTE_NX;
        }

        if (!vm_protect(m->base + lo, (hi - lo) / PAGE_SIZE, fl)) {
            return 0;
        }

        if (this_cpu()->need_resched) {
            sched_yield();
        }
    }
    return 1;
}

/* Scan the executable's .rsrc section for embedded private SxS manifest
   dependencies (<assemblyIdentity ... name="<dir>" .../>) and register any
   matching <exedir>\<dir> containing <dir>.manifest in the process DLL search path. */
static void register_manifest_sxs_dirs(const u8 *img, u64 isz, const PeFile *p,
                                       const char *exe_path)
{
    u32 rrva = 0, rsz = 0;
    pe_dir(p, DIR_RESOURCE, &rrva, &rsz);

    if (!rrva || !rsz || (u64)rrva + rsz > isz || rsz > (16u << 20)) {
        return;
    }

    if (!exe_path || !exe_path[0]) {
        return;
    }

    char exedir[VFS_PATH];
    kstrlcpy(exedir, exe_path, sizeof exedir);
    char *slash = NULL;
    for (char *q = exedir; *q; q++) {
        if (*q == '\\' || *q == '/') {
            slash = q;
        }
    }

    if (!slash) {
        return;
    }

    *slash = 0;

    static const char tag[] = "<assemblyIdentity";
    const usize tag_len = sizeof(tag) - 1;
    const u8 *base = img + rrva;
    for (u64 i = 0; i + tag_len < rsz; i++) {
        if (base[i] != '<' || memcmp(base + i, tag, tag_len) != 0) {
            continue;
        }

        u64 end = i + tag_len;
        while (end < rsz && end - i < 512 && base[end] != '>') {
            end++;
        }

        if (end >= rsz || base[end] != '>') {
            continue;
        }

        int has_pkt = 0;
        for (u64 j = i + tag_len; j + 14 <= end; j++) {
            if (memcmp(base + j, "publicKeyToken", 14) == 0) {
                has_pkt = 1;
                break;
            }
        }

        if (has_pkt) {
            i = end;
            continue;
        }

        for (u64 j = i + tag_len; j + 6 < end; j++) {
            if (memcmp(base + j, "name=", 5) != 0) {
                continue;
            }

            if (j > i + tag_len && base[j - 1] != ' ' && base[j - 1] != '\t' &&
                base[j - 1] != '\r' && base[j - 1] != '\n') {
                continue;
            }

            char qch = (char)base[j + 5];
            if (qch != '"' && qch != '\'') {
                continue;
            }

            u64 s = j + 6, e = s;
            while (e < end && (char)base[e] != qch) {
                e++;
            }

            u64 nlen = e - s;
            if (nlen == 0 || nlen >= 120) {
                break;
            }

            char aname[128];
            int ok = 1;
            for (u64 k = 0; k < nlen; k++) {
                char c = (char)base[s + k];
                if (c < 0x20 || c >= 0x7F || c == '\\' || c == '/' || c == ':') {
                    ok = 0;
                    break;
                }

                aname[k] = c;
            }
            aname[nlen] = 0;

            if (!ok || (aname[0] == '.' && (aname[1] == 0 || aname[1] == '.'))) {
                break;
            }

            char mpath[VFS_PATH], adir[VFS_PATH], found[VFS_PATH];
            ksnprintf(adir, sizeof adir, "%s\\%s", exedir, aname);
            ksnprintf(mpath, sizeof mpath, "%s\\%s.manifest", adir, aname);

            if (vfs_search_file(mpath, found)) {
                vfs_add_dll_dir(adir);
            }

            break;
        }
        i = end;
    }
}

static Module *pe_load_inner(const char *name, int as_exe, int strict)
{
    const BootFile *f = fs_find(name);
    PeFile p;
    const char *err;

    if (!f) {
        return load_fail(name, "file not found");
    }

    if (g_nmods >= MAX_MODULES) {
        return load_fail(name, "too many modules");
    }

    if ((err = pe_parse(f->data, f->size, &p)) != NULL) {
        return load_fail(name, err);
    }

    int proc_wow = (g_proc != NULL && g_proc->is_wow64) ? 1 : 0;
    if (p.is_pe32 != proc_wow) {
        return load_fail(name, p.is_pe32 ? "32-bit image cannot load in 64-bit process"
                                         : "64-bit image cannot load in 32-bit process");
    }

    u16 ch = p.fh->Characteristics;
    int is_dll = (ch & IMAGE_FILE_DLL) != 0;
    u64 isz = p.size_of_image, vsz = page_up(isz), npages = vsz / PAGE_SIZE;

    if (!(ch & IMAGE_FILE_EXECUTABLE_IMAGE)) {
        return load_fail(name, "not an executable image");
    }

    if (as_exe && is_dll) {
        return load_fail(name, "is a DLL, not a program");
    }

    if (!as_exe && !is_dll) {
        return load_fail(name, "is not a DLL");
    }

    if (!isz || isz > (p.is_pe32 ? 0x10000000ull : MAX_IMAGE_SIZE)) {
        return load_fail(name, "bad SizeOfImage");
    }

    if (p.size_of_headers > isz) {
        return load_fail(name, "bad SizeOfHeaders");
    }

    if (p.entry_rva >= isz || (as_exe && !p.entry_rva)) {
        return load_fail(name, "bad entry point");
    }

    for (u32 i = 0; i < p.nsec; i++) {
        const SecHdr *s = &p.sec[i];
        u64 copy = sec_copy(s);

        if ((u64)s->VirtualAddress + sec_extent(s) > isz) {
            return load_fail(name, "section outside the image");
        }

        if (copy && !in_file(s->PointerToRawData, copy, f->size)) {
            return load_fail(name, "section data outside the file");
        }
    }
    u32 rrva, rsz, irva, isize, erva, esz, xrva, xsz, trva, tsz;
    pe_dir(&p, DIR_BASERELOC, &rrva, &rsz);
    pe_dir(&p, DIR_IMPORT, &irva, &isize);
    pe_dir(&p, DIR_EXPORT, &erva, &esz);
    pe_dir(&p, DIR_EXCEPTION, &xrva, &xsz);
    pe_dir(&p, DIR_TLS, &trva, &tsz);

    if (erva && (esz < (u32)sizeof(WinImageExportDir) || (u64)erva + esz > isz)) {
        return load_fail(name, "bad export directory");
    }

    /* Preferred base if possible, else the next slot in IMAGE_AREA.
       For PE32, preferred VA is WOW64_BASE + p.image_base. */
    u64 pref_base = p.is_pe32 ? (WOW64_BASE + p.image_base) : p.image_base;

    u64 base = pref_base;
    if ((base & (PAGE_SIZE - 1)) || !pe_va_ok(base, vsz, 1) || w32_region_overlaps(base, vsz) ||
        !vm_range_free(base, npages)) {
        if (ch & IMAGE_FILE_RELOCS_STRIPPED) {
            ksnprintf(s_msg, sizeof s_msg,
                      "image base 0x%llX is unavailable and the image has no relocations",
                      p.image_base);
            return load_fail(name, s_msg);
        }

        base = (g_img_next + 0xFFFF) & ~0xFFFFull;
        while (base <= HEAP_BASE && vsz <= HEAP_BASE - base &&
               (w32_region_overlaps(base, vsz) || !vm_range_free(base, npages))) {
            base += 0x10000ull;
        }

        if (base > HEAP_BASE || vsz > HEAP_BASE - base) {
            return load_fail(name, "no room for the image");
        }

        g_img_next = base + vsz;
    }

    if (g_nmods >= MAX_MODULES) {
        return load_fail(name, "too many modules");
    }

    if (!vm_map(base, npages, PTE_W | PTE_NX)) {
        return load_fail(name, "out of memory");
    }

    if (g_proc && !vfs_is_ramdisk_img(f)) {
        proc_taint_code(g_proc);
    }

    /* Register before copying/binding so VirtualProtect/VirtualFree cannot touch
       this range while loading and so circular imports terminate. */
    u32 idx = g_nmods++;
    Module *m = &g_mods[idx];
    memset(m, 0, sizeof *m);
    kstrlcpy(m->name, f->name, sizeof m->name);
    m->base = base;
    m->size = isz;
    m->entry = p.entry_rva ? base + p.entry_rva : 0;
    m->stack_reserve = p.stack_reserve;
    m->exp_rva = erva;
    m->exp_size = esz;
    m->exc_rva = xrva;
    m->exc_size = xsz;
    m->tls_slot = ~0u;
    m->is_dll = is_dll;
    m->loading = 1;
    m->ready = 0;
    m->inited = 0;

    u8 *img = (u8 *)base;
    int can_unlock = (g_proc && g_proc->state == P_LOADING);
    memcpy(img, f->data, p.size_of_headers < f->size ? p.size_of_headers : f->size);
    for (u32 i = 0; i < p.nsec; i++) {
        u64 copy = sec_copy(&p.sec[i]);
        if (!copy) {
            continue;
        }

        u8 *dst = img + p.sec[i].VirtualAddress;
        const u8 *src = f->data + p.sec[i].PointerToRawData;
        u64 off = 0;
        while (off < copy) {
            u64 chunk = copy - off;
            if (chunk > (256ull << 10)) {
                chunk = 256ull << 10;
            }

            if (can_unlock) {
                bkl_unlock();
                _enable();
                memcpy(dst + off, src + off, chunk);
                _disable();
                bkl_lock();
            } else {
                memcpy(dst + off, src + off, chunk);
            }

            off += chunk;

            if (this_cpu()->need_resched) {
                sched_yield();
            }
        }
    }

    if (as_exe && g_proc->path[0]) {
        kstrlcpy(m->path, g_proc->path, sizeof m->path);
    } else if (!vfs_search_file(name, m->path)) {
        ksnprintf(m->path, sizeof m->path,
                  p.is_pe32 ? "C:\\PetraOS\\system\\SysWOW64\\%s" : "C:\\PetraOS\\system\\%s",
                  f->name);
    }

    if (base != pref_base && (err = relocate(m, rrva, rsz, base - pref_base, p.is_pe32)) != NULL) {
        m->loading = 0;
        return load_fail(name, err);
    }

    if (p.is_pe32) {
        if (trva && tsz >= (u32)sizeof(WinImageTlsDir32) &&
            (u64)trva + sizeof(WinImageTlsDir32) <= isz) {
            const u8 *td = img + trva;
            u32 ts32 = rd32(td + 0), te32 = rd32(td + 4), tidx32 = rd32(td + 8),
                tcb32 = rd32(td + 12);
            u32 tzero = rd32(td + 16);
            u64 ts = ts32 ? WOW64_BASE + ts32 : 0;
            u64 te = te32 ? WOW64_BASE + te32 : 0;
            u64 tidx = tidx32 ? WOW64_BASE + tidx32 : 0;
            u64 tcb = tcb32 ? WOW64_BASE + tcb32 : 0;

            if (ts <= te && te - ts <= 0x20000 && tzero <= 0x20000) {
                if (g_proc->ntls >= MAX_MODULES) {
                    kprintf("*** %s: TLS slot table full (%u)\n", m->name, MAX_MODULES);
                } else {
                    m->tls_start = ts;
                    m->tls_end = te;
                    m->tls_index_va = tidx;
                    m->tls_cb_va = tcb;
                    m->tls_zero = tzero;
                    m->tls_slot = g_proc->ntls++;

                    if (isz >= 4 && tidx >= base && tidx - base <= isz - 4) {
                        *(u32 *)tidx = m->tls_slot;
                    }
                }
            }
        }
    } else if (trva && tsz >= (u32)sizeof(WinImageTlsDir64) &&
               (u64)trva + sizeof(WinImageTlsDir64) <= isz) {
        const u8 *td = img + trva;
        u64 ts = rd64(td + 0), te = rd64(td + 8), tidx = rd64(td + 16), tcb = rd64(td + 24);

        u32 tzero = rd32(td + 32);
        if (ts <= te && te - ts <= 0x80000 && tzero <= 0x80000) {
            if (g_proc->ntls >= MAX_MODULES) {
                kprintf("*** %s: TLS slot table full (%u)\n", m->name, MAX_MODULES);
            } else {
                m->tls_start = ts;
                m->tls_end = te;
                m->tls_index_va = tidx;
                m->tls_cb_va = tcb;
                m->tls_zero = tzero;
                m->tls_slot = g_proc->ntls++;

                if (isz >= 4 && tidx >= base && tidx - base <= isz - 4) {
                    *(u32 *)tidx = m->tls_slot;
                }
            }
        }
    }

    if (as_exe) {
        register_manifest_sxs_dirs(img, isz, &p, m->path);
    }

    if (!bind_imports(m, irva, strict, p.is_pe32)) {
        m->loading = 0;
        return NULL;
    }

    if (!protect(m, &p)) {
        m->loading = 0;
        return load_fail(name, "cannot set page protections");
    }

    if (!kstricmp(m->name, "ntdll.dll") && !p.is_pe32) {
        g_proc->exc_dispatcher = pe_export(m, "KiUserExceptionDispatcher", 0);

        u64 gtc = pe_export(m, "GetTickCount64", 0);
        if (gtc) {
            *(u64 *)INFO_K32_GTC64 = gtc;
        }

        u64 woa = pe_export(m, "WaitOnAddress", 0);
        if (woa) {
            *(u64 *)INFO_K32_WOA = woa;
        }

        u64 w1 = pe_export(m, "WakeByAddressSingle", 0);
        if (w1) {
            *(u64 *)INFO_K32_WAKE1 = w1;
        }

        u64 wa = pe_export(m, "WakeByAddressAll", 0);
        if (wa) {
            *(u64 *)INFO_K32_WAKEALL = wa;
        }
    }

    m->loading = 0;
    m->ready = 1;

    if (!is_dll) {
        m->inited = 1;
    }

    if (is_dll && g_ninit < MAX_MODULES) {
        g_init_order[g_ninit++] = (u8)idx;
    }

    return m;
}

static Module *pe_load_ex(const char *name, int as_exe, int strict)
{
    if (g_proc->load_depth >= MAX_LOAD_DEPTH) {
        return load_fail(name, "DLL dependency nesting too deep");
    }

    g_proc->load_depth++;
    Module *m = pe_load_inner(name, as_exe, strict);
    g_proc->load_depth--;
    return m;
}

Module *pe_load(const char *name, int as_exe) { return pe_load_ex(name, as_exe, 0); }

Module *pe_load_runtime(const char *name)
{
    int locked = 0;

    if (g_proc && g_proc->loader_mtx.owner != g_thread) {
        img_begin();
        locked = 1;
    }

    u32 nm = g_nmods, ni = g_ninit, ntls = g_proc->ntls;
    u64 saved_img_next = g_img_next;
    u64 saved_exc = g_proc->exc_dispatcher;

    Module *m = pe_load_ex(name, 0, 1);
    if (!m) {
        /* RT-6: if ntdll.dll was loaded during this attempt and published to INFO_K32_*,
           another thread may already be executing inside it; never unmap ntdll.dll or
           revert INFO_K32_* back to kernel stubs. */
        int keep_ntdll = -1;
        for (u32 i = nm; i < g_nmods; i++) {
            if (g_mods[i].ready && !kstricmp(g_mods[i].name, "ntdll.dll")) {
                keep_ntdll = (int)i;
                break;
            }
        }
        for (u32 i = nm; i < g_nmods; i++) {
            if ((int)i == keep_ntdll) {
                continue;
            }

            g_mods[i].loading = 0;

            if (g_mods[i].base && g_mods[i].size) {
                vm_unmap(g_mods[i].base, page_up(g_mods[i].size) / PAGE_SIZE);
            }
        }

        if (keep_ntdll >= 0) {
            Module ntdll_mod = g_mods[keep_ntdll];
            g_mods[nm] = ntdll_mod;
            g_nmods = nm + 1;

            g_ninit = ni;
            if (g_ninit < MAX_MODULES) {
                g_init_order[g_ninit++] = (u8)nm;
            }

            if (ntdll_mod.tls_slot == ~0u) {
                g_proc->ntls = ntls;
            }

            u64 ntdll_end = ntdll_mod.base + page_up(ntdll_mod.size);
            if (saved_img_next < ntdll_end && ntdll_mod.base >= IMAGE_AREA &&
                ntdll_end <= HEAP_BASE) {
                saved_img_next = ntdll_end;
            }

            g_img_next = saved_img_next;
        } else {
            g_nmods = nm;
            g_ninit = ni;
            g_proc->ntls = ntls;
            g_img_next = saved_img_next;

            if (g_proc->exc_dispatcher != saved_exc) {
                g_proc->exc_dispatcher = saved_exc;
                *(u64 *)INFO_K32_GTC64 = builtin_fn(-1, "_PetraTick64");
                *(u64 *)INFO_K32_WOA = builtin_fn(-1, "_PetraKernelWaitOnAddress");
                *(u64 *)INFO_K32_WAKE1 = builtin_fn(-1, "_PetraKernelWakeByAddressSingle");
                *(u64 *)INFO_K32_WAKEALL = builtin_fn(-1, "_PetraKernelWakeByAddressAll");
            }
        }
    }

    if (locked) {
        img_end();
    }

    return m;
}

int pe_subsystem(const char *filename)
{
    const BootFile *f = fs_find(filename);
    PeFile p;

    if (!f || pe_parse(f->data, f->size, &p) || (p.fh->Characteristics & IMAGE_FILE_DLL)) {
        return 0;
    }

    return p.subsystem;
}

/* -------------------------------------------------------------- dump */

/* File pointer for [rva, rva+len) if it lies in the loaded raw data of one
   section (or in the headers), else NULL. *avail = bytes readable at rva. */
static const u8 *fptr_avail(const PeFile *p, u64 rva, u64 *avail)
{
    u64 hdr = p->size_of_headers < p->fsz ? p->size_of_headers : p->fsz;
    for (u32 i = 0; i < p->nsec; i++) {
        const SecHdr *s = &p->sec[i];

        u64 copy = sec_copy(s), o;
        if (rva < s->VirtualAddress || rva - s->VirtualAddress >= copy) {
            continue;
        }

        o = (u64)s->PointerToRawData + (rva - s->VirtualAddress);
        if (o >= p->fsz) {
            return NULL;
        }

        *avail = copy - (rva - s->VirtualAddress);
        if (*avail > p->fsz - o) {
            *avail = p->fsz - o;
        }

        return p->d + o;
    }

    if (rva >= hdr) {
        return NULL;
    }

    *avail = hdr - rva;
    return p->d + rva;
}

static const u8 *fptr(const PeFile *p, u64 rva, u64 len)
{
    u64 avail;
    const u8 *q = fptr_avail(p, rva, &avail);
    return q && avail >= len ? q : NULL;
}

/* NUL-terminated string (at most 255 chars) at rva, or NULL. */
static const char *fstr(const PeFile *p, u64 rva)
{
    u64 avail;
    const u8 *q = fptr_avail(p, rva, &avail);
    for (u64 i = 0; q && i < avail && i < 256; i++) {
        if (!q[i]) {
            return (const char *)q;
        }
    }
    return NULL;
}

/* Does the file export this name? */
static int exports_name(const PeFile *p, const char *name)
{
    u32 rva, size;
    pe_dir(p, DIR_EXPORT, &rva, &size);
    const u8 *ed = rva ? fptr(p, rva, sizeof(WinImageExportDir)) : NULL, *np;
    for (u64 i = 0; ed && i < rd32(ed + 24) && (np = fptr(p, rd32(ed + 32) + 4 * i, 4)) != NULL;
         i++) {
        const char *s = fstr(p, rd32(np));
        if (s && !kstrcmp(s, name)) {
            return 1;
        }
    }
    return 0;
}

static void dump_imports(const PeFile *p)
{
    const BootFile *nf = fs_find("ntdll.dll");
    PeFile ntdll;
    int have_ntdll = nf && !pe_parse(nf->data, nf->size, &ntdll);
    u32 rva, size;
    pe_dir(p, DIR_IMPORT, &rva, &size);

    if (!rva) {
        kprintf("  No imports.\n");
        return;
    }

    kprintf("  Imports:\n");
    for (u64 d = rva;; d += sizeof(WinImageImportDesc)) {
        const u8 *desc = fptr(p, d, sizeof(WinImageImportDesc));
        char norm[MAX_NAME];

        if (d - rva >= sizeof(WinImageImportDesc) * DUMP_MAX) {
            kprintf("    ...\n");
            return;
        }

        if (!desc) {
            kprintf("    (import directory truncated)\n");
            return;
        }

        u64 oft = rd32(desc), name = rd32(desc + 12), ft = rd32(desc + 16);

        if (!name) {
            return;
        }

        const char *dll = fstr(p, name);
        if (!dll) {
            kprintf("    (bad DLL name)\n");
            return;
        }

        int bi = -1, disk = 0;

        if (pe_norm_dll(dll, norm, sizeof norm)) {
            bi = builtin_dll(norm);
            if (bi >= 0 && (pe_find_mod(norm) || pe_override_allowed(norm))) {
                bi = -1;
            }

            disk = bi < 0 && (pe_find_mod(norm) != NULL || fs_find(norm) != NULL);
        }

        kprintf("    %s%s\n", dll,
                bi >= 0 ? " (built-in)"
                : disk  ? " (file on disk)"
                        : " (not found, using built-ins by name)");
        u64 lt = oft ? oft : ft;
        u64 step = p->is_pe32 ? 4ull : 8ull;
        for (u64 i = 0;; i++) {
            const u8 *e = fptr(p, lt + step * i, step);

            if (i >= DUMP_MAX) {
                kprintf("      ...\n");
                break;
            }

            if (!e) {
                kprintf("      (thunk table truncated)\n");
                break;
            }

            u64 v = p->is_pe32 ? (u64)rd32(e) : rd64(e);
            if (!v) {
                break;
            }

            if (p->is_pe32 ? ((v & IMAGE_ORDINAL_FLAG32) != 0)
                           : ((v & IMAGE_ORDINAL_FLAG64) != 0)) {
                char ord[16];
                ksnprintf(ord, sizeof ord, "#%u", (u32)(v & 0xFFFF));
                const char *ntdll_symbol = (bi >= 0 && have_ntdll && pe_ntdll_fallback(norm))
                                               ? pe_ntdll_ordinal_name(norm, ord)
                                               : NULL;
                const char *status = "MISSING";

                if (disk) {
                    status = "file";
                } else if (bi >= 0 && builtin_fn(bi, ord)) {
                    status = "builtin";
                } else if (ntdll_symbol && exports_name(&ntdll, ntdll_symbol)) {
                    status = "ntdll.dll";
                }

                kprintf("      %-32s %s\n", ord, status);
                continue;
            }

            const char *fn = fstr(p, (v & 0x7FFFFFFF) + 2);
            if (!fn) {
                kprintf("      (bad name)\n");
                continue;
            }

            kprintf("      %-32s %s\n", fn,
                    bi >= 0              ? (builtin_fn(bi, fn) ? "builtin"
                                            : have_ntdll && pe_ntdll_fallback(norm) && exports_name(&ntdll, fn)
                                                ? "ntdll.dll"
                                                : "MISSING")
                    : disk               ? "file"
                    : builtin_fn(-1, fn) ? "builtin"
                                         : "MISSING");
        }
    }
}

static void dump_exports(const PeFile *p)
{
    u32 rva, size;
    pe_dir(p, DIR_EXPORT, &rva, &size);

    if (!rva) {
        return;
    }

    const u8 *ed = fptr(p, rva, sizeof(WinImageExportDir));
    if (!ed) {
        kprintf("  Exports: (bad export directory)\n");
        return;
    }

    u32 obase = rd32(ed + 16), nfun = rd32(ed + 20), nnam = rd32(ed + 24);
    u64 afun = rd32(ed + 28), anam = rd32(ed + 32), aord = rd32(ed + 36);
    const char *dn = fstr(p, rd32(ed + 12));
    kprintf("  Exports of %s: %u functions, %u names, ordinal base %u\n", dn ? dn : "?", nfun, nnam,
            obase);
    kprintf("    Ord    RVA       Name\n");
    for (u64 i = 0; i < nnam; i++) {
        const u8 *np = fptr(p, anam + 4 * i, 4), *op = fptr(p, aord + 2 * i, 2), *fp;

        if (i >= DUMP_MAX) {
            kprintf("    ...\n");
            return;
        }

        if (!np || !op) {
            kprintf("    (name table truncated)\n");
            return;
        }

        u16 idx = rd16(op);
        const char *nm = fstr(p, rd32(np));
        u32 frva = idx < nfun && (fp = fptr(p, afun + 4ull * idx, 4)) != NULL ? rd32(fp) : 0;
        kprintf("    %5u  %08X  %s%s\n", obase + idx, frva, nm ? nm : "(bad name)",
                frva >= rva && frva - rva < size ? "  (forwarder)" : "");
    }
}

void pe_dump(const char *filename)
{
    static const char *const subsys[] = {"unknown", "native", "GUI", "console"};
    const BootFile *f = fs_find(filename);
    PeFile p;

    if (!f) {
        kprintf("%s: file not found\n", filename);
        return;
    }

    const char *err = pe_parse(f->data, f->size, &p);

    if (p.fh) {
        u16 ch = p.fh->Characteristics;
        kprintf("%s: machine 0x%X (%s), %u sections, characteristics 0x%04X (%s)\n", f->name,
                p.fh->Machine, machine_name(p.fh->Machine), p.fh->NumberOfSections, ch,
                (ch & IMAGE_FILE_DLL)                ? "DLL"
                : (ch & IMAGE_FILE_EXECUTABLE_IMAGE) ? "EXE"
                                                     : "not executable");
    }

    if (err) {
        kprintf("  %s\n", err);
        return;
    }

    kprintf("  %s, subsystem %u (%s), image base 0x%llX, entry RVA 0x%X, image size 0x%X\n",
            p.is_pe32 ? "PE32" : "PE32+", p.subsystem,
            p.subsystem < 4                                  ? subsys[p.subsystem]
            : p.subsystem == IMAGE_SUBSYSTEM_EFI_APPLICATION ? "EFI"
                                                             : "other",
            p.image_base, p.entry_rva, p.size_of_image);
    kprintf("  Sections:\n    Name      RVA       VirtSize  RawSize   Flags\n");
    for (u32 i = 0; i < p.nsec; i++) {
        const SecHdr *s = &p.sec[i];
        char nm[9];
        u32 c = s->Characteristics;
        for (u32 k = 0; k < 8; k++) {
            nm[k] = s->Name[k] >= 0x20 && s->Name[k] < 0x7F ? s->Name[k] : (s->Name[k] ? '?' : 0);
        }
        nm[8] = 0;
        kprintf("    %-8s  %08X  %08X  %08X  %c%c%c\n", nm, s->VirtualAddress, s->VirtualSize,
                s->SizeOfRawData, (c & IMAGE_SCN_MEM_READ) ? 'R' : '-',
                (c & IMAGE_SCN_MEM_WRITE) ? 'W' : '-', (c & IMAGE_SCN_MEM_EXECUTE) ? 'X' : '-');
    }
    dump_imports(&p);
    dump_exports(&p);
}

/* win32_path.c -- the functions of shlwapi.dll that need the kernel, and version.dll.
 *
 * Functions that only compute on paths and text are in user/ntdll/ntdll_path.c.
 */
#include "win32_int.h"

/* ----------------------------------------------------------- shlwapi.dll */

static u64 path_file_exists(u64 *a, int wide)
{
    char p[VFS_PATH];
    FsStat st;

    if (!a[0] || ucopy(a[0], wide, p, sizeof p) < 0 || !p[0]) {
        return 0;
    }

    return vfs_stat(p, &st) == FS_OK ? 1 : 0;
}

u64 PathFileExistsA(u64 *a) { return path_file_exists(a, 0); }

u64 PathFileExistsW(u64 *a) { return path_file_exists(a, 1); }

/* Minimal version.dll: VS_FIXEDFILEINFO (52 bytes) for Win10 10.0.19045.0 */
static u64 ver_info_size(u64 *a, int idx_handle)
{
    if (a[idx_handle] && uok(a[idx_handle], 4, 1)) {
        *(u32 *)a[idx_handle] = 0;
    }

    return 64;
}

u64 GetFileVersionInfoSizeA(u64 *a) { return ver_info_size(a, 1); }

u64 GetFileVersionInfoSizeW(u64 *a) { return ver_info_size(a, 1); }

u64 GetFileVersionInfoSizeExW(u64 *a) { return ver_info_size(a, 2); }

static u64 ver_info_fill(u64 buf, u32 len)
{
    if (len < 64 || !uok(buf, 64, 1)) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    u8 *p = (u8 *)buf;
    memset(p, 0, 64);
    *(u32 *)(p + 0) = VS_FFI_SIGNATURE;      /* dwSignature */
    *(u32 *)(p + 4) = VS_FFI_STRUCVERSION;   /* dwStrucVersion */
    *(u32 *)(p + 8) = 0x000A0000u;           /* dwFileVersionMS (10.0) */
    *(u32 *)(p + 12) = 0x4A650000u;          /* dwFileVersionLS (19045.0) */
    *(u32 *)(p + 16) = 0x000A0000u;          /* dwProductVersionMS */
    *(u32 *)(p + 20) = 0x4A650000u;          /* dwProductVersionLS */
    *(u32 *)(p + 24) = VS_FFI_FILEFLAGSMASK; /* dwFileFlagsMask */
    *(u32 *)(p + 32) = VOS_NT_WINDOWS32;
    *(u32 *)(p + 36) = VFT_APP;
    *(u16 *)(p + 56) = 0x0409u;       /* VarFileInfo\Translation: lang en-US */
    *(u16 *)(p + 58) = CP_WINUNICODE; /* codepage Unicode (1200) */
    return 1;
}

u64 GetFileVersionInfoA(u64 *a) { return ver_info_fill(a[3], (u32)a[2]); }

u64 GetFileVersionInfoW(u64 *a) { return ver_info_fill(a[3], (u32)a[2]); }

u64 GetFileVersionInfoExW(u64 *a) { return ver_info_fill(a[4], (u32)a[3]); }

static u64 ver_query_value(u64 *a, int wide)
{
    char sub[64];

    if (!a[0] || !a[1] || !a[2] || !a[3]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(a[0], sizeof(WinVsFixedFileInfo), 0) || !uok(a[2], 8, 1) || !uok(a[3], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (ucopy(a[1], wide, sub, sizeof sub) < 0) {
        return fail(ERROR_NOACCESS);
    }

    if (!kstrcmp(sub, "\\")) {
        *(u64 *)a[2] = a[0];
        *(u32 *)a[3] = (u32)sizeof(WinVsFixedFileInfo);
        return 1;
    }

    if (!kstricmp(sub, "\\VarFileInfo\\Translation")) {
        if (!uok(a[0], 60, 0)) {
            return fail(ERROR_NOACCESS);
        }

        *(u64 *)a[2] = a[0] + 56;
        *(u32 *)a[3] = 4;
        return 1;
    }

    *(u64 *)a[2] = 0;
    *(u32 *)a[3] = 0;
    return fail(ERROR_RESOURCE_TYPE_NOT_FOUND);
}

u64 VerQueryValueA(u64 *a) { return ver_query_value(a, 0); }

u64 VerQueryValueW(u64 *a) { return ver_query_value(a, 1); }

u64 SHStrDupW(u64 *a) /* (pszSource, ppwsz) */
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[1] = 0;

    if (!a[0]) {
        return E_INVALIDARG;
    }

    i64 n = ulen(a[0], 1, MAX_STR);
    if (n < 0) {
        return E_INVALIDARG;
    }

    u64 bytes = ((u64)n + 1) * 2ull;

    u64 p = heap_alloc(bytes, 0);
    if (!p) {
        return E_OUTOFMEMORY;
    }

    memcpy((void *)p, (const void *)a[0], (usize)bytes);
    *(u64 *)a[1] = p;
    return S_OK;
}

/* StrRetToBufW(pstr, pidl, pszBuf, cchBuf): STRRET uType at 0, union at 8. */
u64 StrRetToBufW(u64 *a)
{
    u32 cap = (u32)a[3];
    if (!a[0] || !a[2] || !cap || !uok(a[0], 16, 0) || !uok(a[2], (u64)cap * 2ull, 1)) {
        return E_INVALIDARG;
    }

    u32 utype = *(const u32 *)a[0];
    u16 *out = (u16 *)a[2];
    out[0] = 0;

    if (utype == STRRET_WSTR) {
        u64 p = *(const u64 *)(a[0] + 8);
        if (!p) {
            return E_INVALIDARG;
        }

        i64 n = ulen(p, 1, cap - 1);
        if (n < 0) {
            n = 0;
        }

        if ((u64)n >= cap) {
            n = (i64)cap - 1;
        }

        if (n > 0) {
            memcpy(out, (const void *)p, (usize)n * 2);
        }

        out[n] = 0;
        u64 f[1] = {p};
        CoTaskMemFree(f);
        return 0;
    }

    if (utype == STRRET_CSTR) {
        char tmp[260];

        i64 n = ucopy(a[0] + 8, 0, tmp, sizeof tmp);
        if (n < 0) {
            n = 0;
        }

        if ((u64)n >= cap) {
            n = (i64)cap - 1;
        }

        for (i64 i = 0; i < n; i++) {
            out[i] = (u8)tmp[i];
        }
        out[n] = 0;
        return 0;
    }

    if (utype == STRRET_OFFSET && a[1]) {
        u32 off = *(const u32 *)(a[0] + 8);
        char tmp[260];

        i64 n = ucopy(a[1] + off, 0, tmp, sizeof tmp);
        if (n < 0) {
            n = 0;
        }

        if ((u64)n >= cap) {
            n = (i64)cap - 1;
        }

        for (i64 i = 0; i < n; i++) {
            out[i] = (u8)tmp[i];
        }
        out[n] = 0;
        return 0;
    }

    return E_INVALIDARG;
}

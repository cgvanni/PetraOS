/* win32_system.c -- kernel32.dll: smaller functions: versions, volumes, named pipes, languages,
 * processor groups.
 */
#include "win32_int.h"
#include "bootstate.h"

#define ERROR_INVALID_FUNCTION 1

/* ------------------------------------------- smaller functions */

u64 DisableThreadLibraryCalls(u64 *a)
{
    (void)a;
    return 1;
}

u64 CheckRemoteDebuggerPresent(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u32 *)a[1] = 0;
    return 1;
}

u64 SetErrorMode(u64 *a)
{
    VadAux *v = vad_get();
    u32 old = v ? v->err_mode : 0;

    if (v) {
        v->err_mode = (u32)a[0];
    }

    return old;
}

u64 GetErrorMode(u64 *a)
{
    VadAux *v = vad_get();
    (void)a;
    return v ? v->err_mode : 0;
}

/* The flags are not kept. Imported by nss3.dll and Qt5Network.dll. */
u64 SetHandleInformation(u64 *a)
{
    file32_set_handle_info(a[0], (u32)a[1], (u32)a[2]);
    return 1;
}

u64 GetProcessId(u64 *a)
{
    if (a[0] == H_PROCESS) {
        return g_proc->pid;
    }

    u32 pid = sync_get_proc_id(a[0]);
    if (pid) {
        return pid;
    }

    return fail(ERROR_INVALID_HANDLE);
}

u64 FlushProcessWriteBuffers(u64 *a)
{
    (void)a;
    _mm_mfence();
    cpu_tlb_shootdown(g_proc->as);
    return 0;
}

u64 GetNumaHighestNodeNumber(u64 *a)
{
    if (!a[0] || !uok(a[0], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u32 *)a[0] = 0;
    return 1;
}

u64 WTSGetActiveConsoleSessionId(u64 *a)
{
    (void)a;
    return 1;
}

/* There is no paging: locking gives committed pages their memory now. */
u64 VirtualLock(u64 *a) { return vm_user_fill(a[0], a[1], 0) ? 1 : fail(ERROR_NOACCESS); }

/* There is no paging. */
u64 VirtualUnlock(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetProcessWorkingSetSize(u64 *a)
{
    if (a[1] && uok(a[1], 8, 1)) {
        *(u64 *)a[1] = 1ull << 20;
    }

    if (a[2] && uok(a[2], 8, 1)) {
        *(u64 *)a[2] = 512ull << 20;
    }

    return 1;
}

/* There is no paging. Imported by sqlcipher.dll. */
u64 SetProcessWorkingSetSize(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetThreadTimes(u64 *a)
{
    u64 now = time_us() * 10ull + UCRT_EPOCH_DIFF_100NS;

    if (a[1] && uok(a[1], 8, 1)) {
        *(u64 *)a[1] = now;
    }

    if (a[2] && uok(a[2], 8, 1)) {
        *(u64 *)a[2] = 0;
    }

    if (a[3] && uok(a[3], 8, 1)) {
        *(u64 *)a[3] = 0;
    }

    if (a[4] && uok(a[4], 8, 1)) {
        *(u64 *)a[4] = time_us() * 10ull;
    }

    return 1;
}

u64 TerminateThread(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 RtlCaptureStackBackTrace(u64 *a)
{
    (void)a;
    return 0;
}

static u64 LocalLock(u64 *a) { return a[0]; }

static u64 LocalUnlock(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetProcessMitigationPolicy(u64 *a)
{
    (void)a;
    return fail(ERROR_NOT_SUPPORTED);
}

u64 RegisterApplicationRestart(u64 *a)
{
    (void)a;
    return S_OK;
}

u64 OpenSemaphoreW(u64 *a)
{
    (void)a;
    return fail(ERROR_FILE_NOT_FOUND);
}

#define FIND_NLS_MAX_SRC 1048576
#define FIND_NLS_MAX_VAL 65536

u64 FindNLSString(u64 *a)
{
    if (!a[2] || !a[4]) {
        return (u64)-1;
    }

    i32 slen = (i32)a[3], vlen = (i32)a[5];
    if (slen < 0) {
        i64 n = ulen(a[2], 1, FIND_NLS_MAX_VAL);
        if (n < 0) {
            return (u64)-1;
        }

        slen = (i32)n;
    }

    if (vlen < 0) {
        i64 n = ulen(a[4], 1, FIND_NLS_MAX_VAL);
        if (n < 0) {
            return (u64)-1;
        }

        vlen = (i32)n;
    }

    if (slen > FIND_NLS_MAX_SRC || vlen > FIND_NLS_MAX_VAL) {
        set_err(ERROR_INVALID_PARAMETER);
        return (u64)-1;
    }

    if (slen < 0 || vlen < 0 || vlen > slen) {
        set_err(0);
        return (u64)-1;
    }

    if (!uok(a[2], (u64)slen * 2, 0) || !uok(a[4], (u64)vlen * 2, 0)) {
        set_err(ERROR_NOACCESS);
        return (u64)-1;
    }

    int ci = ((u32)a[1] & NORM_IGNORECASE) != 0;
    const u16 *s = (const u16 *)a[2], *v = (const u16 *)a[4];
    u32 cmps = 0;
    for (i32 i = 0; i <= slen - vlen; i++) {
        i32 j = 0;
        for (; j < vlen; j++) {
            if (++cmps >= 4096u && (this_cpu()->need_resched || cmps >= 16384u)) {
                cmps = 0;
                sched_yield();
                proc_check_kill();

                if (!uok(a[2], (u64)slen * 2, 0) || !uok(a[4], (u64)vlen * 2, 0)) {
                    set_err(ERROR_NOACCESS);
                    return (u64)-1;
                }
            }

            u16 c1 = s[i + j], c2 = v[j];
            if (ci && c1 >= 'A' && c1 <= 'Z') {
                c1 += 32;
            }

            if (ci && c2 >= 'A' && c2 <= 'Z') {
                c2 += 32;
            }

            if (c1 != c2) {
                break;
            }
        }

        if (j == vlen) {
            if (a[6] && uok(a[6], 4, 1)) {
                *(i32 *)a[6] = vlen;
            }

            return (u64)i;
        }
    }
    set_err(0);
    return (u64)-1;
}

u64 FoldStringW(u64 *a)
{
    if (!a[1]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i32 slen = (i32)a[2];
    if (slen < 0) {
        i64 n = ulen(a[1], 1, 65536);
        if (n < 0) {
            return fail(ERROR_NOACCESS);
        }

        slen = (i32)n + 1;
    }

    if (!uok(a[1], (u64)slen * 2, 0)) {
        return fail(ERROR_NOACCESS);
    }

    i32 cap = (i32)a[4];
    if (!cap) {
        return (u64)slen;
    }

    if (cap < slen) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!a[3] || !uok(a[3], (u64)slen * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[3], (const void *)a[1], (usize)slen * 2);
    return (u64)slen;
}

u64 RegCreateKeyW(u64 *a)
{
    u64 ex[9] = {a[0], a[1], 0, 0, 0, KEY_ALL_ACCESS, 0, a[2], 0};
    return RegCreateKeyExW(ex);
}

u64 RegDeleteKeyExW(u64 *a)
{
    u64 dk[2] = {a[0], a[1]};
    return RegDeleteKeyW(dk);
}

u64 RegSetKeyValueW(u64 *a)
{
    u64 target = a[0];

    if (a[1]) {
        char sub[256];

        int base = reg_resolve_hkey(a[0]);
        if (base < 0) {
            return ERROR_INVALID_HANDLE;
        }

        if (ucopy(a[1], 1, sub, sizeof sub) < 0) {
            return ERROR_INVALID_PARAMETER;
        }

        if (sub[0]) {
            int idx = reg_walk(base, sub, 1, NULL);
            if (idx < 0) {
                return ERROR_NOT_ENOUGH_MEMORY;
            }

            target = H_REG0 + (u64)idx * 4;
        }
    }

    u64 sv[6] = {target, a[2], 0, a[3], a[4], a[5]};
    return RegSetValueExW(sv);
}

u64 GetDpiForMonitor(u64 *a)
{
    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = USER_DEFAULT_SCREEN_DPI;
    }

    if (a[3] && uok(a[3], 4, 1)) {
        *(u32 *)a[3] = USER_DEFAULT_SCREEN_DPI;
    }

    return S_OK;
}

u64 WaitForMultipleObjects(u64 *a);

u64 CoWaitForMultipleHandles(u64 *a)
{
    u64 wm[4] = {a[2], a[3], 0, a[1]};

    u64 r = WaitForMultipleObjects(wm);
    if (r == WAIT_TIMEOUT) {
        return RPC_E_TIMEOUT;
    }

    if (r == WAIT_FAILED) {
        return E_INVALIDARG;
    }

    if (a[4] && uok(a[4], 4, 1)) {
        *(u32 *)a[4] = (u32)r;
    }

    return S_OK;
}

u64 VariantInit(u64 *a)
{
    usize sz = g_proc && g_proc->is_wow64 ? 16 : sizeof(WinVariant);
    if (a[0] && uok(a[0], sz, 1)) {
        memset((void *)a[0], 0, sz);
    }

    return 0;
}

u64 VariantClear(u64 *a)
{
    usize sz = g_proc && g_proc->is_wow64 ? 16 : sizeof(WinVariant);
    if (!a[0] || !uok(a[0], sz, 1)) {
        return (u64)(u32)E_INVALIDARG;
    }

    u16 vt = *(const u16 *)a[0];
    if (vt == 8u) { /* VT_BSTR */
        u64 bstr =
            g_proc && g_proc->is_wow64 ? (u64) * (const u32 *)(a[0] + 8) : *(const u64 *)(a[0] + 8);
        if (bstr) {
            if (g_proc && g_proc->is_wow64) {
                bstr += WOW64_BASE;
            }

            u64 fa[1] = {bstr};
            SysFreeString(fa);
        }
    }

    memset((void *)a[0], 0, sz);
    return 0; /* S_OK */
}

u64 VariantCopy(u64 *a) /* (pvargDest, pvargSrc) */
{
    usize sz = g_proc && g_proc->is_wow64 ? 16 : sizeof(WinVariant);
    if (!a[0] || !a[1] || !uok(a[0], sz, 1) || !uok(a[1], sz, 0)) {
        return (u64)(u32)E_INVALIDARG;
    }

    if (a[0] == a[1]) {
        return 0;
    }

    u64 ca[1] = {a[0]};
    VariantClear(ca);
    memcpy((void *)a[0], (const void *)a[1], sz);

    if (*(const u16 *)a[1] == 8u) { /* VT_BSTR */
        u64 src =
            g_proc && g_proc->is_wow64 ? (u64) * (const u32 *)(a[1] + 8) : *(const u64 *)(a[1] + 8);
        if (src) {
            if (g_proc && g_proc->is_wow64) {
                src += WOW64_BASE;
            }

            u64 la[1] = {src};
            u32 byte_len = (u32)SysStringByteLen(la);
            u64 sa[2] = {src, byte_len};

            u64 dup = SysAllocStringByteLen(sa);
            if (!dup) {
                memset((void *)a[0], 0, sz);
                return (u64)(u32)E_OUTOFMEMORY;
            }

            if (g_proc && g_proc->is_wow64) {
                *(u32 *)(a[0] + 8) = (u32)dup;
            } else {
                *(u64 *)(a[0] + 8) = dup;
            }
        }
    }

    return 0; /* S_OK */
}

u64 ConvertDefaultLocale(u64 *a)
{
    u32 lcid = (u32)a[0];
    if (lcid == 0u || lcid == 0x0400u || lcid == 0x0800u) {
        return 0x0409u;
    }

    return lcid;
}

u64 GlobalFlags(u64 *a)
{
    (void)a;
    return 0;
}

u64 GlobalHandle(u64 *a) { return a[0]; }

u64 PathStripToRootW(u64 *a)
{
    if (!a[0] || !uok(a[0], 8, 1)) {
        return 0;
    }

    u16 *p = (u16 *)a[0];
    if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':') {
        if (p[2] == '\\' || p[2] == '/') {
            p[3] = 0;
        } else {
            p[2] = 0;
        }

        return 1;
    }

    return 0;
}

u64 PathIsUNCW(u64 *a)
{
    if (!a[0] || !uok(a[0], 6, 0)) {
        return 0;
    }

    const u16 *p = (const u16 *)a[0];
    return (p[0] == '\\' && p[1] == '\\') ? 1 : 0;
}

u64 GetVersion(u64 *a)
{
    (void)a;
    return (19045ull << 16) | 0x000Aull; /* Windows 10.0 build 19045 */
}

u64 GetVersionExA(u64 *a)
{
    if (!a[0] || !uok(a[0], sizeof(WinOsVersionInfoA), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)a[0];
    if (cb < (u32)sizeof(WinOsVersionInfoA) || !uok(a[0], cb, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u8 *p = (u8 *)a[0];
    memset(p + 4, 0, cb - 4);
    *(u32 *)(p + 4) = 10;     /* dwMajorVersion */
    *(u32 *)(p + 8) = 0;      /* dwMinorVersion */
    *(u32 *)(p + 12) = 19045; /* dwBuildNumber */
    *(u32 *)(p + 16) = VER_PLATFORM_WIN32_NT;
    return 1;
}

u64 GetVersionExW(u64 *a)
{
    if (!a[0] || !uok(a[0], sizeof(WinOsVersionInfoW), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)a[0];
    if (cb < (u32)sizeof(WinOsVersionInfoW) || !uok(a[0], cb, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u8 *p = (u8 *)a[0];
    memset(p + 4, 0, cb - 4);
    *(u32 *)(p + 4) = 10;     /* dwMajorVersion */
    *(u32 *)(p + 8) = 0;      /* dwMinorVersion */
    *(u32 *)(p + 12) = 19045; /* dwBuildNumber */
    *(u32 *)(p + 16) = VER_PLATFORM_WIN32_NT;
    return 1;
}

u64 GetUserDefaultLangID(u64 *a)
{
    (void)a;
    return 0x0409;
}

u64 GetUserGeoID(u64 *a)
{
    (void)a;
    return 244;
} /* United States */

u64 GetGeoInfoW(u64 *a)
{
    u32 cap = (u32)a[3];
    if (!cap) {
        return 3;
    }

    if (cap < 3) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    return copy_out_str(a[2], cap, "US", 1, 1);
}

u64 GetUserPreferredUILanguages(u64 *a)
{
    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = 1;
    }

    if (!a[3] || !uok(a[3], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cap = *(u32 *)a[3];
    static const u16 en[] = {'e', 'n', '-', 'U', 'S', 0, 0};

    if (!a[2] || cap < 7) {
        *(u32 *)a[3] = 7;
        return a[2] ? fail(ERROR_INSUFFICIENT_BUFFER) : 1;
    }

    if (!uok(a[2], 14, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[2], en, sizeof en);
    *(u32 *)a[3] = 7;
    return 1;
}

u64 GetCurrencyFormatW(u64 *a)
{
    /* Copy input string directly to output buffer */
    u32 cap = (u32)a[5];
    char tmp[128];

    i64 n = w32_ucopy(a[2], 1, tmp, sizeof tmp);
    if (n < 0) {
        return fail(ERROR_NOACCESS);
    }

    if (!cap) {
        return (u64)n + 1;
    }

    if ((u64)cap < (u64)n + 1) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    return copy_out_str(a[4], cap, tmp, 1, 1);
}

u64 TzSpecificLocalTimeToSystemTime(u64 *a)
{
    if (!uok(a[1], 16, 0) || !uok(a[2], 16, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[2], (const void *)a[1], 16);
    return 1;
}

u64 GetLongPathNameW(u64 *a)
{
    char tmp[VFS_PATH];

    i64 n = w32_ucopy(a[0], 1, tmp, sizeof tmp);
    if (n < 0) {
        return fail(ERROR_NOACCESS);
    }

    return copy_out_str(a[1], a[1] ? (u32)a[2] : 0, tmp, 1, 0);
}

static u64 get_volume_info(u64 *a, int wide, int by_handle)
{
    char exro_lab[32];
    const char *label = fs_mounted() ? fs_label() : "PETRAOS";
    const char *fsname = "exFAT";
    u32 serial = 0x50455452u;
    u32 flags = 0x00000003u;
    char drv = 'C';

    if (by_handle) {
        char hdrv = file32_handle_drive(a[0]);
        if (!hdrv) {
            return fail(ERROR_INVALID_HANDLE);
        }

        drv = hdrv;
    } else if (a[0]) {
        char root[32];

        if (w32_ucopy(a[0], wide, root, sizeof root) >= 2 && root[1] == ':') {
            char c = root[0];
            if (c >= 'a' && c <= 'z') {
                c = (char)(c - 32);
            }

            drv = c;
        }
    }

    if (drv >= 'D' && drv <= 'K') {
        if (!exfat_ro_label(drv, exro_lab, sizeof exro_lab)) {
            return fail(ERROR_PATH_NOT_FOUND);
        }

        label = exro_lab;
        serial = exfat_ro_serial(drv);
        flags = 0x00080003u; /* FILE_READ_ONLY_VOLUME | FILE_CASE_PRESERVED_NAMES |
                                FILE_UNICODE_ON_DISK */
    } else if (drv == 'W') {
        if (!ntfs_mounted()) {
            return fail(ERROR_PATH_NOT_FOUND);
        }

        label = ntfs_label();
        fsname = "NTFS";
        flags = 0x00080003u;
    }

    if (a[1] && (u32)a[2] > 0) {
        copy_out_trunc(a[1], (u32)a[2], label, wide);
    }

    if (a[3] && uok(a[3], 4, 1)) {
        *(u32 *)a[3] = serial;
    }

    if (a[4] && uok(a[4], 4, 1)) {
        *(u32 *)a[4] = 255;
    }

    if (a[5] && uok(a[5], 4, 1)) {
        *(u32 *)a[5] = flags;
    }

    if (a[6] && (u32)a[7] > 0) {
        copy_out_trunc(a[6], (u32)a[7], fsname, wide);
    }

    return 1;
}

u64 GetVolumeInformationA(u64 *a) { return get_volume_info(a, 0, 0); }

u64 GetVolumeInformationW(u64 *a) { return get_volume_info(a, 1, 0); }

u64 GetVolumeInformationByHandleW(u64 *a) { return get_volume_info(a, 1, 1); }

u64 RaiseFailFastException(u64 *a)
{
    u32 code = STATUS_STACK_BUFFER_OVERRUN;

    if (a[0] && uok(a[0], 4, 0)) {
        code = *(const u32 *)a[0];
    }

    proc_exit(code);
}

u64 GetVolumeNameForVolumeMountPointW(u64 *a)
{
    (void)a;
    return fail(ERROR_FILE_NOT_FOUND);
}

u64 GetVolumePathNamesForVolumeNameW(u64 *a)
{
    (void)a;
    return fail(ERROR_FILE_NOT_FOUND);
}

u64 OpenFileMappingW(u64 *a)
{
    (void)a;
    return fail(ERROR_FILE_NOT_FOUND);
}

u64 CreateHardLinkW(u64 *a)
{
    (void)a;
    return fail(ERROR_ACCESS_DENIED);
}

u64 CreateSymbolicLinkW(u64 *a)
{
    (void)a;
    return fail(ERROR_ACCESS_DENIED);
}

u64 DeviceIoControl(u64 *a)
{
    (void)a;
    return fail(ERROR_INVALID_PARAMETER);
}

/* Cancel pending overlapped pipe or socket I/O on handle a[0]. */
u64 CancelIo(u64 *a)
{
    file32_pipe_cancel_io(a[0], 0);
    file32_flock_cancel_io(a[0], 0);
    file32_dir_watch_cancel(a[0], 0);
    sock_cancel_io(a[0], 0);
    return 1;
}

u64 CancelIoEx(u64 *a)
{
    if (file32_pipe_cancel_io(a[0], a[1])) {
        return 1;
    }

    if (file32_flock_cancel_io(a[0], a[1])) {
        return 1;
    }

    if (file32_dir_watch_cancel(a[0], a[1])) {
        return 1;
    }

    if (sock_cancel_io(a[0], a[1])) {
        return 1;
    }

    return fail(ERROR_NOT_FOUND);
}

static u64 get_overlapped_result_impl(u64 h, u64 ov, u64 pn, int wait, int is_w64)
{
    u64 ov_sz = is_w64 ? sizeof(WinOverlapped32) : sizeof(WinOverlapped);

    if (!ov) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(ov, ov_sz, 0) || (pn && !uok(pn, sizeof(u32), 1))) {
        return fail(ERROR_NOACCESS);
    }

    {
        u32 sbytes = 0, serr = 0;

        int sr = sock_ov_complete(h, ov, wait, &sbytes, NULL, &serr);
        if (sr < 0) {
            return fail(serr);
        }

        if (sr > 0) {
            if (pn && uok(pn, sizeof(u32), 1)) {
                *(u32 *)pn = sbytes;
            }

            return 1;
        }
    }

    u64 st = is_w64 ? (u64)((const WinOverlapped32 *)ov)->internal
                    : ((const WinOverlapped *)ov)->internal;
    if (st == STATUS_PENDING) {
        u32 dbytes = 0;

        int dr = file32_dir_ov_wait(h, ov, wait, &dbytes);
        if (dr < 0) {
            return fail(ERROR_IO_INCOMPLETE);
        }

        if (dr == 0) {
            if (!wait) {
                return fail(ERROR_IO_INCOMPLETE);
            }

            if (!file32_flock_ov_wait(h, ov)) {
                file32_pipe_ov_wait(h, ov);
            }
        }

        if (!uok(ov, ov_sz, 0)) {
            return fail(ERROR_NOACCESS);
        }

        st = is_w64 ? (u64)((const WinOverlapped32 *)ov)->internal
                    : ((const WinOverlapped *)ov)->internal;
        if (st == STATUS_PENDING) {
            return fail(ERROR_IO_INCOMPLETE); /* never return TRUE while still pending */
        }
    }

    if (pn && uok(pn, sizeof(u32), 1)) {
        *(u32 *)pn = is_w64 ? ((const WinOverlapped32 *)ov)->internal_high
                            : (u32)((const WinOverlapped *)ov)->internal_high;
    }

    if (st == STATUS_PIPE_BROKEN) {
        return fail(ERROR_BROKEN_PIPE);
    }

    if (st == STATUS_CANCELLED) {
        return fail(ERROR_OPERATION_ABORTED);
    }

    if (st == STATUS_END_OF_FILE) {
        return fail(ERROR_HANDLE_EOF);
    }

    if (st == STATUS_FILE_LOCK_CONFLICT) {
        return fail(ERROR_LOCK_VIOLATION);
    }

    if ((st & 0xC0000000u) == 0xC0000000u) {
        return fail(ERROR_IO_DEVICE);
    }

    return 1;
}

u64 GetOverlappedResult(u64 *a) /* (hFile, lpOverlapped, lpTransferred, bWait) */
{
    return get_overlapped_result_impl(a[0], a[1], a[2], (u32)a[3] != 0, 0);
}

u64 win32_get_overlapped_result_w64(u64 h, u64 ov32_va, u64 pn_va, int wait)
{
    return get_overlapped_result_impl(h, ov32_va, pn_va, wait, 1);
}

u64 ReadFileEx(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 WriteFileEx(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 CreateEventW(u64 *a);
u64 ResetEvent(u64 *a);
u64 CloseHandle(u64 *a);

u64 FindFirstChangeNotificationW(u64 *a)
{
    char path[VFS_PATH];

    if (!a[0] || ucopy(a[0], 1, path, sizeof path) < 0 || !path[0]) {
        return fail_h(ERROR_INVALID_PARAMETER);
    }

    FsStat st;

    int r = vfs_stat(path, &st);
    if (r == FS_ENOENT && kstricmp(path, "C:\\Windows\\System32\\drivers\\etc") == 0) {
        /* Virtual system hosts directory reported via GetSystemDirectoryW:
           allow watchers (e.g. Chromium DNS hosts monitor) to wait quietly. */
        u64 ea[4] = {0, 1, 0, 0};
        u64 h = CreateEventW(ea);
        return h ? h : INVALID_HANDLE_VAL;
    }

    if (r != FS_OK) {
        return fail_h(r == FS_ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED);
    }

    if (!(st.attr & FS_ATTR_DIR)) {
        return fail_h(ERROR_DIRECTORY);
    }

    u64 ea[4] = {0, 1, 0, 0}; /* manual-reset, initially unsignaled */
    u64 h = CreateEventW(ea);
    return h ? h : INVALID_HANDLE_VAL;
}

u64 FindNextChangeNotification(u64 *a) { return ResetEvent(a); }

u64 FindCloseChangeNotification(u64 *a) { return CloseHandle(a); }

u64 stub_k32_null(u64 *a)
{
    (void)a;
    return 0;
}

u64 stub_k32_true(u64 *a)
{
    (void)a;
    return 1;
}

u64 stub_k32_handle(u64 *a)
{
    (void)a;
    return 0x80001ull;
}

int sync_signal_object(u64 h);
u64 WaitForSingleObjectEx(u64 *a);

u64 SignalObjectAndWait(u64 *a)
{
    if (!sync_signal_object(a[0])) {
        return WAIT_FAILED;
    }

    u64 w[3] = {a[1], a[2], a[3]};
    return WaitForSingleObjectEx(w);
}

u64 SystemFunction036(u64 *a) /* RtlGenRandom(buf, len) */
{
    return prng_fill(a[0], (u32)a[1]) ? 1 : fail(ERROR_NOACCESS);
}

u64 stub_reg_notfound(u64 *a)
{
    (void)a;
    return ERROR_FILE_NOT_FOUND;
}

static u64 stub_reg_no_more(u64 *a)
{
    (void)a;
    return ERROR_NO_MORE_ITEMS;
}

u64 SysAllocString(u64 *a)
{
    if (!a[0]) {
        return 0;
    }

    i64 n = ulen(a[0], 1, MAX_STR);
    if (n < 0) {
        return 0;
    }

    u64 b[2] = {a[0], (u64)n};
    return SysAllocStringLen(b);
}

u64 StringFromGUID2(u64 *a)
{
    if (!a[0] || !uok(a[0], 16, 0) || (i32)a[2] < 39 || !uok(a[1], 78, 1)) {
        return 0;
    }

    const u8 *g = (const u8 *)a[0];
    char s[40];
    ksnprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
              *(const u32 *)(g + 0), *(const u16 *)(g + 4), *(const u16 *)(g + 6), g[8], g[9],
              g[10], g[11], g[12], g[13], g[14], g[15]);
    uwrite_chars(a[1], s, 39, 1);
    return 39;
}

u64 CoGetApartmentType(u64 *a)
{
    if (a[0] && uok(a[0], 4, 1)) {
        *(u32 *)a[0] = APTTYPE_MTA;
    }

    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = 0;
    }

    return 0;
}

u64 DwmIsCompositionEnabled(u64 *a)
{
    if (a[0] && uok(a[0], 4, 1)) {
        *(u32 *)a[0] = 0;
    }

    return S_OK;
}

u64 GetUserProfileDirectoryW(u64 *a)
{
    if (!a[2] || !uok(a[2], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    const char *path = fs_mounted() ? "C:\\Home" : "C:\\";
    win32_ensure_dir(path);
    u32 need = (u32)kstrlen(path) + 1u;
    u32 cap = *(u32 *)a[2];
    *(u32 *)a[2] = need;

    if (!a[1] || cap < need) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    return copy_out_str(a[1], cap, path, 1, 0) ? 1 : 0;
}

u64 WindowsCreateString(u64 *a)
{
    u32 len = (u32)a[1];

    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_INVALIDARG;
    }

    if (!len) {
        *(u64 *)a[2] = 0;
        return 0;
    }

    if (a[0] && !uok(a[0], (u64)len * 2, 0)) {
        return E_INVALIDARG;
    }

    u64 p = heap_alloc(4ull + ((u64)len + 1) * 2ull, HEAP_ZERO_MEMORY);
    if (!p) {
        return E_OUTOFMEMORY;
    }

    *(u32 *)p = len;

    if (a[0]) {
        memcpy((void *)(p + 4), (const void *)a[0], (usize)len * 2);
    }

    *(u64 *)a[2] = p;
    return 0;
}

u64 WindowsCreateStringReference(u64 *a)
{
    u64 b[3] = {a[0], a[1], a[3]};
    return WindowsCreateString(b);
}

u64 WindowsDeleteString(u64 *a)
{
    if (a[0]) {
        heap_free(a[0]);
    }

    return 0;
}

u64 WindowsGetStringLen(u64 *a) { return (a[0] && uok(a[0], 4, 0)) ? *(const u32 *)a[0] : 0; }

u64 WindowsGetStringRawBuffer(u64 *a)
{
    u32 len = (a[0] && uok(a[0], 4, 0)) ? *(const u32 *)a[0] : 0;

    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = len;
    }

    return a[0] ? (a[0] + 4) : (INFO_BASE + 0x3E2Aull); /* empty NUL u16 */
}

u64 WindowsIsStringEmpty(u64 *a) { return WindowsGetStringLen(a) == 0 ? 1 : 0; }

u64 ws2_htons(u64 *a)
{
    u16 v = (u16)a[0];
    return (u16)((v >> 8) | (v << 8));
}

u64 ws2_htonl(u64 *a)
{
    u32 v = (u32)a[0];
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
}

/* ------------------------------------------- languages, names, process attributes */

u64 HeapSetInformation(u64 *a)
{
    (void)a;
    return 1;
} /* hostname.exe, findstr.exe, where.exe */

u64 SetThreadUILanguage(u64 *a)
{
    return (u16)(a[0] ? a[0] : 0x0409u);
} /* sort.exe, where.exe, hostname.exe */

u64 GetThreadUILanguage(u64 *a)
{
    (void)a;
    return 0x0409u;
}

u64 GetUserDefaultUILanguage(u64 *a)
{
    (void)a;
    return 0x0409u;
}

u64 GetSystemDefaultUILanguage(u64 *a)
{
    (void)a;
    return 0x0409u;
}

u64 SetThreadPreferredUILanguages(u64 *a)
{
    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = 1;
    }

    return 1;
}

u64 GetThreadPreferredUILanguages(u64 *a) { return GetUserPreferredUILanguages(a); }

u64 GetThreadLocale(u64 *a)
{
    (void)a;
    return 0x0409u;
}

u64 SetThreadLocale(u64 *a)
{
    (void)a;
    return 1;
}

/* ApiSetQueryApiSetPresence(PCUNICODE_STRING Namespace, PBOOLEAN Present) -> NTSTATUS */
u64 ApiSetQueryApiSetPresence(u64 *a)
{
    if (!a[1] || !uok(a[1], 1, 1)) {
        return STATUS_INVALID_PARAMETER;
    }

    *(u8 *)a[1] = 0;

    if (!a[0] || !uok(a[0], 16, 0)) {
        return STATUS_INVALID_PARAMETER;
    }

    u16 byte_len = *(const u16 *)a[0];

    u64 buf = *(const u64 *)(a[0] + 8);
    if (!buf || !byte_len) {
        return 0;
    }

    u32 nch = byte_len / 2u;
    if (nch > 127) {
        nch = 127;
    }

    if (!uok(buf, (u64)nch * 2ull, 0)) {
        return STATUS_ACCESS_VIOLATION;
    }

    char name[128];
    for (u32 i = 0; i < nch; i++) {
        u16 c = ((const u16 *)buf)[i];
        name[i] = c < 0x100 ? (char)c : '?';
    }
    name[nch] = 0;

    if (!kstrnicmp(name, "api-ms-win-core-", 16) || !kstrnicmp(name, "api-ms-win-crt-", 15) ||
        !kstrnicmp(name, "api-ms-win-security-", 20) ||
        !kstrnicmp(name, "api-ms-win-downlevel-", 21) ||
        !kstrnicmp(name, "api-ms-win-base-util-", 21) ||
        !kstrnicmp(name, "api-ms-win-eventing-", 20) ||
        !kstrnicmp(name, "api-ms-win-service-", 19) || !kstrnicmp(name, "api-ms-win-shcore-", 18) ||
        !kstrnicmp(name, "api-ms-win-shell-", 17) || !kstrnicmp(name, "ext-ms-win-kernel32-", 20) ||
        !kstrnicmp(name, "ext-ms-win-shell-", 17) || !kstrnicmp(name, "ext-ms-win-ntuser-", 18)) {
        *(u8 *)a[1] = 1;
    }

    return STATUS_SUCCESS;
}

u64 IsDBCSLeadByte(u64 *a)
{
    (void)a;
    return 0;
}

u64 IsDBCSLeadByteEx(u64 *a)
{
    (void)a;
    return 0;
}

u64 SetFileApisToOEM(u64 *a)
{
    (void)a;
    return 0;
}

u64 SetFileApisToANSI(u64 *a)
{
    (void)a;
    return 0;
}

static u64 get_temp_path(u64 *a, int wide) /* (BufferLength, Buffer) */
{
    char tmp[MAX_PATH];
    win32_temp_path(tmp, sizeof tmp);
    return copy_out_str(a[1], (u32)a[0], tmp, wide, 0);
}

u64 GetTempPathA(u64 *a) { return get_temp_path(a, 0); }

u64 GetTempPathW(u64 *a) { return get_temp_path(a, 1); }

u64 GetTempPath2A(u64 *a) { return get_temp_path(a, 0); }

u64 GetTempPath2W(u64 *a) { return get_temp_path(a, 1); }

static u64 get_short_path(u64 *a, int wide) /* (longPath, shortPath, cchBuf) */
{
    char tmp[VFS_PATH];

    if (ucopy(a[0], wide, tmp, sizeof tmp) < 0) {
        return fail(ERROR_NOACCESS);
    }

    return copy_out_str(a[1], a[1] ? (u32)a[2] : 0, tmp, wide, 0);
}

u64 GetShortPathNameA(u64 *a) { return get_short_path(a, 0); }

u64 GetShortPathNameW(u64 *a) { return get_short_path(a, 1); }

u64 GetLogicalDriveStringsA(u64 *a) /* (nBufferLength, lpBuffer) */
{
    u32 mask =
        (1u << ('C' - 'A')) | exfat_ro_drive_mask() | (ntfs_mounted() ? 1u << ('W' - 'A') : 0u);
    char buf[26 * 4 + 1];
    u32 total = 0;
    for (int i = 0; i < 26; i++) {
        if (!(mask & (1u << i))) {
            continue;
        }

        buf[total++] = (char)('A' + i);
        buf[total++] = ':';
        buf[total++] = '\\';
        buf[total++] = 0;
    }
    buf[total++] = 0;

    u32 cap = (u32)a[0];
    if (cap < total) {
        return total;
    }

    if (!a[1] || !uok(a[1], total, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[1], buf, total);
    return total - 1;
}

static u64 get_computer_name(u64 buf, u64 psize, int wide, u32 small_err)
{
    static const char name[] = "PETRAOS";
    u32 len = sizeof name - 1;

    if (!psize || !uok(psize, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cap = *(const u32 *)psize;
    if (!buf || cap < len + 1) {
        *(u32 *)psize = len + 1;
        return fail(small_err);
    }

    if (!uok(buf, ((u64)len + 1) << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(buf, name, (u64)len + 1, wide);
    *(u32 *)psize = len;
    return 1;
}

u64 GetComputerNameA(u64 *a) { return get_computer_name(a[0], a[1], 0, ERROR_BUFFER_OVERFLOW); }

u64 GetComputerNameW(u64 *a) { return get_computer_name(a[0], a[1], 1, ERROR_BUFFER_OVERFLOW); }

u64 GetComputerNameExA(u64 *a) { return get_computer_name(a[1], a[2], 0, ERROR_MORE_DATA); }

u64 GetComputerNameExW(u64 *a) { return get_computer_name(a[1], a[2], 1, ERROR_MORE_DATA); }

/* IdnToAscii / IdnToUnicode(dwFlags, lpSrc, cchSrc, lpDst, cchDst) -- ASCII passthrough for
 * curl.exe. */
static u64 idn_passthrough(u64 *a)
{
    u64 src = a[1], dst = a[3];
    i32 csrc = (i32)a[2], cdst = (i32)a[4];

    if (!src || cdst < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 n;

    if (csrc < 0) {
        i64 l = ulen(src, 1, MAX_STR);
        if (l < 0) {
            return fail(ERROR_NOACCESS);
        }

        n = (u64)l + 1;
    } else {
        n = (u32)csrc;
        if (!uok(src, n * 2, 0)) {
            return fail(ERROR_NOACCESS);
        }
    }

    if (!cdst) {
        return n;
    }

    if ((u64)(u32)cdst < n) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!dst || !uok(dst, n * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)dst, (const void *)src, (usize)(n * 2));
    return n;
}

u64 IdnToAscii(u64 *a) { return idn_passthrough(a); }

u64 IdnToUnicode(u64 *a) { return idn_passthrough(a); }

u64 MulDiv(u64 *a)
{
    i32 num = (i32)a[0], mul = (i32)a[1], den = (i32)a[2];

    if (!den) {
        return (u64)(u32)-1;
    }

    i64 prod = (i64)num * (i64)mul;
    int neg = (prod < 0) ^ (den < 0);
    u64 up = prod < 0 ? (u64)(-prod) : (u64)prod;
    u64 ud = den < 0 ? (u64)(-(i64)den) : (u64)den;

    u64 res = (up + ud / 2) / ud;
    if ((!neg && res > 0x7FFFFFFFull) || (neg && res > 0x80000000ull)) {
        return (u64)(u32)-1;
    }

    i32 r = neg ? (i32)(-(i64)res) : (i32)res;
    return (u64)(u32)r;
}

/* A program has the terminal it was started in, or none; that does not change. Pale Moon calls
 * these. */
u64 FreeConsole(u64 *a)
{
    (void)a;
    return 1;
}

u64 AllocConsole(u64 *a)
{
    (void)a;
    return 1;
}

u64 AttachConsole(u64 *a)
{
    (void)a;
    return 1;
}

/* ProcThreadAttributeList minimal negotiation (git.exe). */
u64 InitializeProcThreadAttributeList(u64 *a) /* (lpList, dwCount, dwFlags, lpSize) */
{
    if (!a[3] || !uok(a[3], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cnt = (u32)a[1];
    if (cnt > 64) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 need = 16ull + (u64)cnt * 24ull;
    u64 have = *(const u64 *)a[3];
    *(u64 *)a[3] = need;

    if (!a[0] || have < need) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!uok(a[0], need, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memset((void *)a[0], 0, (usize)need);
    *(u32 *)a[0] = cnt;
    return 1;
}

u64 UpdateProcThreadAttribute(u64 *a)
{
    /* (lpList, dwFlags, Attribute, lpValue, cbSize, lpPreviousValue, lpReturnSize) */
    u64 lp = a[0];
    if (!lp || !uok(lp, 16, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 cap = *(const u32 *)(lp + 0);
    u32 cnt = *(const u32 *)(lp + 4);

    if (cap > 64) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 need = 16ull + (u64)cap * 24ull;
    if (!uok(lp, need, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (u32 i = 0; i < cnt && i < cap; i++) {
        u64 *ent = (u64 *)(lp + 16ull + (u64)i * 24ull);
        if (ent[0] == a[2]) {
            ent[1] = a[3];
            ent[2] = a[4];
            return 1;
        }
    }

    if (cnt >= cap) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    u64 *ent = (u64 *)(lp + 16ull + (u64)cnt * 24ull);
    ent[0] = a[2]; /* Attribute */
    ent[1] = a[3]; /* lpValue */
    ent[2] = a[4]; /* cbSize */
    *(u32 *)(lp + 4) = cnt + 1;
    return 1;
}

u64 DeleteProcThreadAttributeList(u64 *a)
{
    (void)a;
    return 0;
}

u64 stub_invalid_func(u64 *a)
{
    (void)a;
    return fail(ERROR_INVALID_FUNCTION);
}

u64 stub_not_supported(u64 *a)
{
    (void)a;
    return fail(ERROR_NOT_SUPPORTED);
}

/* ------------------------------------------- WinMM / Processor Groups / UxTheme */

u64 timeGetTime(u64 *a)
{
    (void)a;
    return (u32)(time_us() / 1000ull);
}

u64 timeGetDevCaps(u64 *a) /* (LPTIMECAPS ptc, UINT cbtc) */
{
    if (!a[0] || (u32)a[1] < (u32)sizeof(WinTimeCaps) || !uok(a[0], sizeof(WinTimeCaps), 1)) {
        return TIMERR_NOCANDO;
    }

    u32 tc[2] = {1u, 1000000u};
    memcpy((void *)a[0], tc, sizeof tc);
    return TIMERR_NOERROR;
}

static u64 proc_cpu_mask(void)
{
    u32 nc = (u32)cpu_count();
    if (!nc) {
        nc = 1;
    }

    return nc >= 64 ? ~0ull : (1ull << nc) - 1;
}

u64 GetProcessGroupAffinity(u64 *a) /* (hProcess, GroupCount, GroupArray) */
{
    if (!a[1] || !uok(a[1], 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u16 cap = *(const u16 *)a[1];
    *(u16 *)a[1] = 1;

    if (cap < 1 || !a[2]) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!uok(a[2], 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u16 *)a[2] = 0;
    return 1;
}

u64 GetThreadGroupAffinity(u64 *a) /* (hThread, pGroupAffinity) */
{
    u32 gsz = IS_WOW64 ? (u32)sizeof(WinGroupAffinity32) : (u32)sizeof(WinGroupAffinity);
    if (!a[1] || !uok(a[1], gsz, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u8 ga[sizeof(WinGroupAffinity)];
    memset(ga, 0, sizeof ga);

    if (IS_WOW64) {
        *(u32 *)(ga + 0) = (u32)proc_cpu_mask();
        *(u16 *)(ga + 4) = 0;
    } else {
        *(u64 *)(ga + 0) = proc_cpu_mask();
        *(u16 *)(ga + 8) = 0;
    }

    memcpy((void *)a[1], ga, gsz);
    return 1;
}

u64 SetThreadGroupAffinity(u64 *a) /* (hThread, pGroupAffinity, pPrevGroupAffinity) */
{
    u32 gsz = IS_WOW64 ? (u32)sizeof(WinGroupAffinity32) : (u32)sizeof(WinGroupAffinity);
    if (!a[1] || !uok(a[1], gsz, 0)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (a[2]) {
        if (!uok(a[2], gsz, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u8 ga[sizeof(WinGroupAffinity)];
        memset(ga, 0, sizeof ga);

        if (IS_WOW64) {
            *(u32 *)(ga + 0) = (u32)proc_cpu_mask();
            *(u16 *)(ga + 4) = 0;
        } else {
            *(u64 *)(ga + 0) = proc_cpu_mask();
            *(u16 *)(ga + 8) = 0;
        }

        memcpy((void *)a[2], ga, gsz);
    }

    return 1;
}

u64 GetActiveProcessorCount(u64 *a) /* (GroupNumber) */
{
    u16 grp = (u16)a[0];
    if (grp != 0 && grp != ALL_PROCESSOR_GROUPS) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 nc = (u32)cpu_count();
    return nc ? nc : 1;
}

u64 GetActiveProcessorGroupCount(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetMaximumProcessorCount(u64 *a) { return GetActiveProcessorCount(a); }

u64 GetMaximumProcessorGroupCount(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetCurrentProcessorNumberEx(u64 *a) /* (PPROCESSOR_NUMBER) */
{
    if (a[0] && uok(a[0], 4, 1)) {
        *(u16 *)(a[0] + 0) = 0;
        *(u8 *)(a[0] + 2) = (u8)cpu_index();
        *(u8 *)(a[0] + 3) = 0;
    }

    return 0;
}

u64 GetNumaNodeProcessorMask(u64 *a) /* (Node, ProcessorMask) */
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)a[1] = proc_cpu_mask();
    return 1;
}

u64 GetThemeSysColor(u64 *a)
{
    (void)a;
    return 0x00F0F0F0u;
}

/* Global & per-process local atom tables (ATOM 0xC000..0xC0FF; integer atoms 1..0xBFFF). */
#define MAX_GATOMS 256
typedef struct GAtom {
    u32 refs;
    Process *owner; /* NULL for global atoms; owning Process* for local atoms */
    char name[256];
} GAtom;
static GAtom s_gatoms[MAX_GATOMS];
static GAtom s_latoms[MAX_GATOMS];

static u64 atom_add(GAtom *tbl, Process *owner, u64 p, int wide)
{
    if (!p) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (IS_INTRESOURCE(p)) {
        return p;
    }

    char name[256];

    i64 n = ucopy(p, wide, name, sizeof name);
    if (n < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (n == 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (name[0] == '#') {
        u32 v = 0;
        int ok = name[1] != 0;
        for (int i = 1; name[i]; i++) {
            if (name[i] < '0' || name[i] > '9') {
                ok = 0;
                break;
            }

            v = v * 10u + (u32)(name[i] - '0');
            if (v >= MAXINTATOM) {
                ok = 0;
                break;
            }
        }

        if (ok && v > 0) {
            return v;
        }
    }

    int free_i = -1;
    for (int i = 0; i < MAX_GATOMS; i++) {
        if (tbl[i].refs && tbl[i].owner == owner && !kstricmp(tbl[i].name, name)) {
            tbl[i].refs++;
            return ATOM_BASE + (u64)i;
        }

        if (!tbl[i].refs && free_i < 0) {
            free_i = i;
        }
    }

    if (free_i < 0) {
        kprintf("win32: %s atom table full (MAX_GATOMS=%d)\n", owner ? "local" : "global",
                MAX_GATOMS);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    tbl[free_i].refs = 1;
    tbl[free_i].owner = owner;
    kstrlcpy(tbl[free_i].name, name, sizeof tbl[free_i].name);
    return ATOM_BASE + (u64)free_i;
}

static u64 atom_find(GAtom *tbl, Process *owner, u64 str, int wide)
{
    if (!str) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (IS_INTRESOURCE(str)) {
        return str;
    }

    char name[256];

    i64 n = ucopy(str, wide, name, sizeof name);
    if (n < 0) {
        return fail(ERROR_NOACCESS);
    }

    if (n == 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (name[0] == '#') {
        u32 v = 0;
        int ok = name[1] != 0;
        for (int i = 1; name[i]; i++) {
            if (name[i] < '0' || name[i] > '9') {
                ok = 0;
                break;
            }

            v = v * 10u + (u32)(name[i] - '0');
            if (v >= MAXINTATOM) {
                ok = 0;
                break;
            }
        }

        if (ok && v > 0) {
            return v;
        }
    }

    for (int i = 0; i < MAX_GATOMS; i++) {
        if (tbl[i].refs && tbl[i].owner == owner && !kstricmp(tbl[i].name, name)) {
            return ATOM_BASE + (u64)i;
        }
    }
    return fail(ERROR_FILE_NOT_FOUND);
}

static u64 atom_delete(GAtom *tbl, Process *owner, u16 atom)
{
    if (atom >= (u32)ATOM_BASE && (u32)(atom - (u32)ATOM_BASE) < MAX_GATOMS) {
        GAtom *g = &tbl[atom - (u32)ATOM_BASE];
        if (g->refs && g->owner == owner) {
            if (--g->refs == 0) {
                g->owner = NULL;
            }
        }
    }

    return 0;
}

static u64 atom_get_name(GAtom *tbl, Process *owner, u64 *a, int wide)
{
    u16 atom = (u16)a[0];

    i32 cap = (i32)a[2];
    if (!a[1] || cap <= 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    char tmp[256];
    const char *src = NULL;

    if (atom > 0 && atom < MAXINTATOM) {
        ksnprintf(tmp, sizeof tmp, "#%u", (u32)atom);
        src = tmp;
    } else if (atom >= (u32)ATOM_BASE && (u32)(atom - (u32)ATOM_BASE) < MAX_GATOMS &&
               tbl[atom - (u32)ATOM_BASE].refs && tbl[atom - (u32)ATOM_BASE].owner == owner) {
        src = tbl[atom - (u32)ATOM_BASE].name;
    } else {
        return fail(ERROR_INVALID_HANDLE);
    }

    usize n = kstrlen(src);
    if (n >= (usize)cap) {
        n = (usize)cap - 1;
    }

    if (!uok(a[1], ((u64)n + 1) << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(a[1], src, n, wide);

    if (wide) {
        ((u16 *)a[1])[n] = 0;
    } else {
        ((char *)a[1])[n] = 0;
    }

    return (u64)n;
}

u64 GlobalAddAtomA(u64 *a) { return atom_add(s_gatoms, NULL, a[0], 0); }
u64 GlobalAddAtomW(u64 *a) { return atom_add(s_gatoms, NULL, a[0], 1); }
u64 GlobalFindAtomA(u64 *a) { return atom_find(s_gatoms, NULL, a[0], 0); }
u64 GlobalFindAtomW(u64 *a) { return atom_find(s_gatoms, NULL, a[0], 1); }
u64 GlobalDeleteAtom(u64 *a) { return atom_delete(s_gatoms, NULL, (u16)a[0]); }
u64 GlobalGetAtomNameA(u64 *a) { return atom_get_name(s_gatoms, NULL, a, 0); }
u64 GlobalGetAtomNameW(u64 *a) { return atom_get_name(s_gatoms, NULL, a, 1); }

u64 AddAtomA(u64 *a) { return atom_add(s_latoms, g_proc, a[0], 0); }
u64 AddAtomW(u64 *a) { return atom_add(s_latoms, g_proc, a[0], 1); }
u64 FindAtomA(u64 *a) { return atom_find(s_latoms, g_proc, a[0], 0); }
u64 FindAtomW(u64 *a) { return atom_find(s_latoms, g_proc, a[0], 1); }
u64 DeleteAtom(u64 *a) { return atom_delete(s_latoms, g_proc, (u16)a[0]); }
u64 GetAtomNameA(u64 *a) { return atom_get_name(s_latoms, g_proc, a, 0); }
u64 GetAtomNameW(u64 *a) { return atom_get_name(s_latoms, g_proc, a, 1); }

void win32_atoms_proc_exit(Process *p)
{
    for (int i = 0; i < MAX_GATOMS; i++) {
        if (s_latoms[i].refs && s_latoms[i].owner == p) {
            s_latoms[i].refs = 0;
            s_latoms[i].owner = NULL;
        }
    }
}

u64 QueryFullProcessImageNameW(u64 *a) /* (hProcess, dwFlags, lpExeName, lpdwSize) */
{
    if (!a[2] || !a[3] || !uok(a[3], 4, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 cap = *(const u32 *)a[3];
    if (!cap) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    u64 b[3] = {0, a[2], cap};

    u64 n = get_mod_filename(b, 1);
    if (!n) {
        return 0;
    }

    if (n >= cap) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    *(u32 *)a[3] = (u32)n;
    return 1;
}

/* BuildExplicitAccessWithNameW(pExplicitAccess, pTrusteeName, AccessPermissions, AccessMode,
   Inheritance). EXPLICIT_ACCESS_W is 48 bytes on x64. */
u64 BuildExplicitAccessWithNameW(u64 *a)
{
    if (a[0] && uok(a[0], sizeof(WinExplicitAccessW), 1)) {
        u8 ea[sizeof(WinExplicitAccessW)];
        memset(ea, 0, sizeof ea);
        *(u32 *)(ea + 0) = (u32)a[2]; /* grfAccessPermissions */
        *(u32 *)(ea + 4) = (u32)a[3]; /* grfAccessMode */
        *(u32 *)(ea + 8) = (u32)a[4]; /* grfInheritance */
        *(u32 *)(ea + 28) = TRUSTEE_IS_NAME;
        *(u64 *)(ea + 40) = a[1]; /* ptstrName */
        memcpy((void *)a[0], ea, sizeof ea);
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Installer drive service (installer.exe only)                       */
/* ------------------------------------------------------------------ */
static int installer_caller_ok(void)
{
    return g_installer_mode && g_proc && proc_has_trust_cap(g_proc, TRUST_CAP_INSTALLER);
}

/* PetraInstallList(PetraInstallDriveAbi *out, u32 max_out) -> count, or ~0ull on denied */
u64 PetraInstallList(u64 *a)
{
    if (!installer_caller_ok()) {
        return (u64)-1;
    }

    u32 max_out = (u32)a[1];
    if (!a[0] || max_out == 0) {
        return 0;
    }

    if (max_out > PETRA_INSTALL_MAX_DRIVES) {
        max_out = PETRA_INSTALL_MAX_DRIVES;
    }

    u64 bytes = (u64)max_out * sizeof(PetraInstallDriveAbi);
    if (!uok(a[0], bytes, 1)) {
        return (u64)-1;
    }

    u64 npages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;

    PetraInstallDriveAbi *kbuf = (PetraInstallDriveAbi *)pages_alloc(npages, 0);
    if (!kbuf) {
        return 0;
    }

    int n = install_list_drives(kbuf, (int)max_out);
    if (n > 0) {
        u64 out_bytes = (u64)n * sizeof(PetraInstallDriveAbi);
        if (uok(a[0], out_bytes, 1)) {
            memcpy((void *)a[0], kbuf, out_bytes);
        } else {
            n = -1;
        }
    }

    pages_free(kbuf, npages);
    return (u64)(i64)n;
}

/* PetraInstallClaim(const PetraInstallClaimAbi *req) -> PETRA_INST_* */
u64 PetraInstallClaim(u64 *a)
{
    if (!installer_caller_ok()) {
        return PETRA_INST_ERR_DENIED;
    }

    if (!a[0] || !uok(a[0], sizeof(PetraInstallClaimAbi), 0)) {
        return PETRA_INST_ERR_INVAL;
    }

    PetraInstallClaimAbi req;
    memcpy(&req, (const void *)a[0], sizeof req);
    return install_claim_drive(g_proc->pid, &req);
}

/* PetraInstallRead(u64 lba, u64 count, void *buf) -> PETRA_INST_* */
u64 PetraInstallRead(u64 *a)
{
    if (!installer_caller_ok()) {
        return PETRA_INST_ERR_DENIED;
    }

    u64 lba = a[0], count = a[1], ub = a[2];

    u64 max_cnt = PETRA_INSTALL_MAX_IO_BYTES / PETRA_SYSTEM_SECTOR_SIZE;
    if (!ub || count == 0 || count > max_cnt) {
        return PETRA_INST_ERR_INVAL;
    }

    u64 bytes = count * PETRA_SYSTEM_SECTOR_SIZE;
    if (!uok(ub, bytes, 1)) {
        return PETRA_INST_ERR_INVAL;
    }

    u64 npages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;

    void *kbuf = pages_alloc(npages, 1);
    if (!kbuf) {
        return PETRA_INST_ERR_IO;
    }

    u32 rc = install_read_blocks(g_proc->pid, lba, count, kbuf);
    if (rc == PETRA_INST_OK) {
        if (uok(ub, bytes, 1)) {
            memcpy((void *)ub, kbuf, bytes);
        } else {
            rc = PETRA_INST_ERR_INVAL;
        }
    }

    pages_free(kbuf, npages);
    return rc;
}

/* PetraInstallWrite(u64 lba, u64 count, const void *buf) -> PETRA_INST_* */
u64 PetraInstallWrite(u64 *a)
{
    if (!installer_caller_ok()) {
        return PETRA_INST_ERR_DENIED;
    }

    u64 lba = a[0], count = a[1], ub = a[2];

    u64 max_cnt = PETRA_INSTALL_MAX_IO_BYTES / PETRA_SYSTEM_SECTOR_SIZE;
    if (!ub || count == 0 || count > max_cnt) {
        return PETRA_INST_ERR_INVAL;
    }

    u64 bytes = count * PETRA_SYSTEM_SECTOR_SIZE;
    if (!uok(ub, bytes, 0)) {
        return PETRA_INST_ERR_INVAL;
    }

    u64 npages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;

    void *kbuf = pages_alloc(npages, 1);
    if (!kbuf) {
        return PETRA_INST_ERR_IO;
    }

    memcpy(kbuf, (const void *)ub, bytes);
    u32 rc = install_write_blocks(g_proc->pid, lba, count, kbuf);
    pages_free(kbuf, npages);
    return rc;
}

/* PetraInstallFlush(void) -> PETRA_INST_* */
u64 PetraInstallFlush(u64 *a)
{
    (void)a;

    if (!installer_caller_ok()) {
        return PETRA_INST_ERR_DENIED;
    }

    return install_flush_drive(g_proc->pid);
}

/* PetraInstallRelease(void) -> PETRA_INST_* */
u64 PetraInstallRelease(u64 *a)
{
    (void)a;

    if (!installer_caller_ok()) {
        return PETRA_INST_ERR_DENIED;
    }

    return install_release_drive(g_proc->pid);
}

typedef struct InstallFwCtx {
    PetraInstallFwAbi *out;
    u32 max_out;
    u32 count;
} InstallFwCtx;

static void install_fw_add(InstallFwCtx *c, u32 dev_id, u32 kind, const char *name,
                           const char *purpose, const char *exact_file)
{
    for (u32 i = 0; i < c->count; i++) {
        if (c->out[i].dev_id == dev_id) {
            return;
        }
    }

    if (c->count >= c->max_out) {
        return;
    }

    PetraInstallFwAbi *e = &c->out[c->count++];
    memset(e, 0, sizeof *e);
    e->dev_id = dev_id;
    e->kind = kind;
    kstrlcpy(e->name, name, sizeof e->name);
    kstrlcpy(e->purpose, purpose, sizeof e->purpose);

    if (exact_file) {
        kstrlcpy(e->exact_file, exact_file, sizeof e->exact_file);
    }
}

static void install_fw_pci_cb(const PciDev *d, const char *cls_name, void *ctx)
{
    (void)cls_name;
    InstallFwCtx *c = (InstallFwCtx *)ctx;

    if (d->vendor == PCI_VENDOR_AMD) {
        if (d->device == PCI_DEV_NAVI21_XTX || d->device == PCI_DEV_NAVI21_XTXH ||
            d->device == PCI_DEV_NAVI21_KXTX || d->device == PCI_DEV_NAVI21_PRO_W68 ||
            d->device == PCI_DEV_NAVI21_PRO_V620 || d->device == PCI_DEV_NAVI21_PRO_W69) {
            install_fw_add(c, PETRA_FW_DEV_AMD_NAVI21, PETRA_FW_KIND_GPU,
                           "AMD Radeon RX 6900 XT graphics",
                           "Needed for games, 3D programs and local AI", NULL);
        } else if (d->device == PCI_DEV_PHOENIX_1 || d->device == PCI_DEV_HAWK_POINT) {
            install_fw_add(c, PETRA_FW_DEV_AMD_PHOENIX, PETRA_FW_KIND_GPU,
                           "AMD Radeon 780M graphics", "Needed for games, 3D programs and local AI",
                           NULL);
        } else if (d->device == PCI_DEV_PHOENIX_2) {
            install_fw_add(c, PETRA_FW_DEV_AMD_PHOENIX2, PETRA_FW_KIND_GPU,
                           "AMD Radeon 740M graphics", "Needed for games, 3D programs and local AI",
                           NULL);
        }
    } else if (d->vendor == PCI_VENDOR_NVIDIA && d->device >= 0x2200u && d->device <= 0x223Fu) {
        install_fw_add(c, PETRA_FW_DEV_NV_GA102, PETRA_FW_KIND_GPU,
                       "NVIDIA GeForce RTX 3080 graphics",
                       "Needed for games, 3D programs and local AI", NULL);
    } else if ((d->vendor == PCI_VENDOR_MEDIATEK &&
                (d->device == 0x0616u || d->device == 0x7922u)) ||
               (d->vendor == PCI_VENDOR_ITTIM && d->device == 0x7922u)) {
        install_fw_add(c, PETRA_FW_DEV_MTK_MT7922, PETRA_FW_KIND_WIFI, "MediaTek MT7922 Wi-Fi",
                       "Needed for Wi-Fi. A network cable works without it", NULL);
    } else if (d->vendor == PCI_VENDOR_INTEL && d->device == 0x2723u) {
        install_fw_add(c, PETRA_FW_DEV_IWL_AX200, PETRA_FW_KIND_WIFI, "Intel Wi-Fi 6 AX200",
                       "Needed for Wi-Fi. A network cable works without it",
                       "iwlwifi\\iwlwifi-cc-a0-77.ucode");
    } else if (d->vendor == PCI_VENDOR_INTEL &&
               (d->device == 0x06F0u || d->device == 0x02F0u || d->device == 0x34F0u ||
                d->device == 0x3DF0u || d->device == 0x43F0u || d->device == 0x4DF0u ||
                d->device == 0xA0F0u)) {
        install_fw_add(c, PETRA_FW_DEV_IWL_AX201, PETRA_FW_KIND_WIFI, "Intel Wi-Fi 6 AX201",
                       "Needed for Wi-Fi. A network cable works without it", NULL);
    }
}

/* PetraInstallProbeFw(PetraInstallFwAbi *out, u32 max_out) -> count, or ~0ull on denied */
u64 PetraInstallProbeFw(u64 *a)
{
    if (!installer_caller_ok()) {
        return (u64)-1;
    }

    u32 max_out = (u32)a[1];
    if (!a[0] || max_out == 0) {
        return 0;
    }

    if (max_out > PETRA_INSTALL_MAX_FW) {
        max_out = PETRA_INSTALL_MAX_FW;
    }

    u64 bytes = (u64)max_out * sizeof(PetraInstallFwAbi);
    if (!uok(a[0], bytes, 1)) {
        return (u64)-1;
    }

    PetraInstallFwAbi tmp[PETRA_INSTALL_MAX_FW];
    InstallFwCtx ctx = {tmp, max_out, 0};
    pci_enum_all(install_fw_pci_cb, &ctx);

    if (ctx.count > 0) {
        memcpy((void *)a[0], tmp, (u64)ctx.count * sizeof(PetraInstallFwAbi));
    }

    return ctx.count;
}

/* PetraInstallPower(u32 action) -> PETRA_INST_ERR_DENIED if disallowed (never returns on ok) */
u64 PetraInstallPower(u64 *a)
{
    if (!installer_caller_ok()) {
        return PETRA_INST_ERR_DENIED;
    }

    u32 act = (u32)a[0];
    if (act != PETRA_POWER_SHUTDOWN && act != PETRA_POWER_REBOOT) {
        return PETRA_INST_ERR_INVAL;
    }

    install_release_drive(g_proc->pid);
    fs_sync_freeze_timeout(5000);

    if (act == PETRA_POWER_REBOOT) {
        acpi_reboot();
    } else {
        acpi_shutdown();
    }

    return PETRA_INST_OK;
}

/* PetraInstallDmesg(char *out, u32 cap) -> bytes written (excluding NUL), or ~0ull on denied */
u64 PetraInstallDmesg(u64 *a)
{
    if (!installer_caller_ok()) {
        return (u64)-1;
    }

    u32 cap = (u32)a[1];
    if (!a[0] || cap == 0) {
        return 0;
    }

    if (cap > 65536u) {
        cap = 65536u;
    }

    if (!uok(a[0], cap, 1)) {
        return (u64)-1;
    }

    u64 npages = ((u64)cap + PAGE_SIZE - 1) / PAGE_SIZE;

    char *kbuf = (char *)pages_alloc(npages, 0);
    if (!kbuf) {
        return 0;
    }

    usize n = dmesg_copy(kbuf, cap);
    if (n > 0 && uok(a[0], n, 1)) {
        memcpy((void *)a[0], kbuf, n);
    } else if (n > 0) {
        n = 0;
    }

    pages_free(kbuf, npages);
    return (u64)n;
}

/* ------------------------------------------------------------------ */
/* A/B Updater drive service (updater.exe & settings.exe only)        */
/* ------------------------------------------------------------------ */
static int updater_worker_ok(void)
{
    return !g_installer_mode && g_proc && !g_proc->tx_id &&
           proc_has_trust_cap(g_proc, TRUST_CAP_UPDATER);
}

static int updater_ui_or_worker_ok(void)
{
    return !g_installer_mode && g_proc && !g_proc->tx_id &&
           (proc_has_trust_cap(g_proc, TRUST_CAP_UPDATER) ||
            proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY));
}

/* PetraUpdateInfo(PetraUpdateInfoAbi *out, u32 sz) -> 1 on ok, 0 on error */
u64 PetraUpdateInfo(u64 *a)
{
    if (!updater_ui_or_worker_ok()) {
        return 0;
    }

    if (!a[0] || (u32)a[1] < sizeof(PetraUpdateInfoAbi)) {
        return 0;
    }

    if (!uok(a[0], sizeof(PetraUpdateInfoAbi), 1)) {
        return 0;
    }

    PetraUpdateInfoAbi info;

    if (!update_get_info(&info)) {
        return 0;
    }

    if (!uok(a[0], sizeof info, 1)) {
        return 0;
    }

    memcpy((void *)a[0], &info, sizeof info);
    return 1;
}

/* PetraUpdateReadSpare(u64 off_bytes, u64 len_bytes, void *buf) -> PETRA_UPD_* */
u64 PetraUpdateReadSpare(u64 *a)
{
    if (!updater_worker_ok()) {
        return PETRA_UPD_ERR_DENIED;
    }

    u64 off = a[0], len = a[1], ub = a[2];

    if (!ub || len == 0 || len > PETRA_INSTALL_MAX_IO_BYTES) {
        return PETRA_UPD_ERR_INVAL;
    }

    if ((off % PETRA_SYSTEM_SECTOR_SIZE) != 0 || (len % PETRA_SYSTEM_SECTOR_SIZE) != 0) {
        return PETRA_UPD_ERR_INVAL;
    }

    if (!uok(ub, len, 1)) {
        return PETRA_UPD_ERR_INVAL;
    }

    u64 npages = (len + PAGE_SIZE - 1) / PAGE_SIZE;

    void *kbuf = pages_alloc(npages, 1);
    if (!kbuf) {
        return PETRA_UPD_ERR_IO;
    }

    u32 rc = update_read_spare(g_proc->pid, off, len, kbuf);
    if (rc == PETRA_UPD_OK) {
        if (uok(ub, len, 1)) {
            memcpy((void *)ub, kbuf, len);
        } else {
            rc = PETRA_UPD_ERR_INVAL;
        }
    }

    pages_free(kbuf, npages);
    return rc;
}

/* PetraUpdateWriteSpare(u64 off_bytes, u64 len_bytes, const void *buf) -> PETRA_UPD_* */
u64 PetraUpdateWriteSpare(u64 *a)
{
    if (!updater_worker_ok()) {
        return PETRA_UPD_ERR_DENIED;
    }

    u64 off = a[0], len = a[1], ub = a[2];

    if (!ub || len == 0 || len > PETRA_INSTALL_MAX_IO_BYTES) {
        return PETRA_UPD_ERR_INVAL;
    }

    if ((off % PETRA_SYSTEM_SECTOR_SIZE) != 0 || (len % PETRA_SYSTEM_SECTOR_SIZE) != 0) {
        return PETRA_UPD_ERR_INVAL;
    }

    if (!uok(ub, len, 0)) {
        return PETRA_UPD_ERR_INVAL;
    }

    u64 npages = (len + PAGE_SIZE - 1) / PAGE_SIZE;

    void *kbuf = pages_alloc(npages, 1);
    if (!kbuf) {
        return PETRA_UPD_ERR_IO;
    }

    memcpy(kbuf, (const void *)ub, len);
    u32 rc = update_write_spare(g_proc->pid, off, len, kbuf);
    pages_free(kbuf, npages);
    return rc;
}

/* PetraUpdateFlushSpare(void) -> PETRA_UPD_* */
u64 PetraUpdateFlushSpare(u64 *a)
{
    (void)a;

    if (!updater_worker_ok()) {
        return PETRA_UPD_ERR_DENIED;
    }

    return update_flush_spare(g_proc->pid);
}

/* PetraUpdateCommit(const char *new_version) -> PETRA_UPD_* */
u64 PetraUpdateCommit(u64 *a)
{
    if (!updater_worker_ok()) {
        return PETRA_UPD_ERR_DENIED;
    }

    if (!a[0]) {
        return PETRA_UPD_ERR_INVAL;
    }

    char ver[32];

    i64 n = w32_ucopy(a[0], 0, ver, sizeof ver);
    if (n <= 0 || n >= (i64)sizeof(ver)) {
        return PETRA_UPD_ERR_INVAL;
    }

    return update_commit(g_proc->pid, ver);
}

/* PetraUpdateSetState(u32 action) -> PETRA_UPD_* */
u64 PetraUpdateSetState(u64 *a)
{
    if (!updater_ui_or_worker_ok()) {
        return PETRA_UPD_ERR_DENIED;
    }

    u32 act = (u32)a[0];
    if (act == PETRA_UPD_ACT_REBOOT) {
        if (!proc_has_trust_cap(g_proc, TRUST_CAP_UPDATER) &&
            (!g_gui || !wm_caller_has_hw_input(g_proc))) {
            return PETRA_UPD_ERR_DENIED;
        }

        fs_sync_freeze_timeout(5000);
        acpi_reboot();
        return PETRA_UPD_OK;
    }

    return update_set_state(act);
}

/* PetraUpdateDmesg(char *out, u32 cap) -> bytes written, or ~0ull on denied */
u64 PetraUpdateDmesg(u64 *a)
{
    if (!updater_ui_or_worker_ok()) {
        return (u64)-1;
    }

    u32 cap = (u32)a[1];
    if (!a[0] || cap == 0) {
        return 0;
    }

    if (cap > 65536u) {
        cap = 65536u;
    }

    if (!uok(a[0], cap, 1)) {
        return (u64)-1;
    }

    u64 npages = ((u64)cap + PAGE_SIZE - 1) / PAGE_SIZE;

    char *kbuf = (char *)pages_alloc(npages, 0);
    if (!kbuf) {
        return 0;
    }

    usize n = dmesg_copy(kbuf, cap);
    if (n > 0 && uok(a[0], n, 1)) {
        memcpy((void *)a[0], kbuf, n);
    } else if (n > 0) {
        n = 0;
    }

    pages_free(kbuf, npages);
    return (u64)n;
}

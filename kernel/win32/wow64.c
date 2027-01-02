/* wow64.c -- 32-bit x86 (WoW64) syscall dispatcher and Win32 ABI thunking layer.
 *
 * 32-bit compatibility-mode user code executes Win32 APIs through 16-byte thunks
 * in WOW64_THUNK_BASE:
 *   mov eax, nr
 *   int 80h
 *   ret stack_bytes     (or plain ret for 0-arg / __cdecl varargs)
 *
 * cpu.c dispatches vector 0x80 for WoW64 threads to wow64_syscall(TrapFrame *tf).
 * All 32-bit user pointers in [0x00010000, 0x7FFF0000) map 1-to-1 to kernel-view
 * user addresses [WOW64_BASE + 0x00010000, WOW64_BASE + 0x7FFF0000).
 * Because (u32)WOW64_BASE == 0, any 64-bit pointer returned by the kernel Win32
 * implementation automatically truncates to its exact 32-bit user address in EAX.
 *
 * APIs whose 32-bit structs, out-parameters, or 64-bit integer arguments differ
 * from x64 use per-thread scratch space at TEB32 + TEB32_WOW64_SCRATCH (1.5 KB)
 * to stage 64-bit structs safely without racing across threads.
 *
 * Known gaps:
 *   - 32-bit wsprintfA/W reject format strings of 256 or more characters and
 *     calls requiring more than 8 staged vararg slots (or 10 stack dwords).
 *   - SHGetDesktopFolder returns E_NOTIMPL in WoW64 rather than exposing an
 *     x64 IShellFolder vtable to 32-bit callers.
 */
#include "win32_int.h"

#define TEB32_WOW64_SCRATCH 0x1200ull /* 3.5 KB per-thread staging area in TEB32 */
#define W64_MAX_CACHE       4096u

typedef u64 (*W64CustomFn)(const u32 *raw, SysFn orig, const char *name);

typedef struct W64Desc {
    const char *name;
    u8 stack_dwords;    /* stdcall dwords to pop (0 = cdecl or 0-arg) */
    u8 ret64;           /* 1 = returns 64-bit int in EDX:EAX */
    u16 ptr_mask;       /* bit i: arg i is 32-bit ptr (0->0, <64K->as-is) */
    u16 sext_mask;      /* bit i: arg i sign-extends -16..-1 pseudo-handles */
    W64CustomFn custom; /* optional custom struct/out-param marshaler */
} W64Desc;

/* --------------------------------------------------- pointer & scratch helpers */

static u64 w64_ptr(u32 p32)
{
    if (!p32) {
        return 0;
    }

    if (p32 < (u32)(WOW64_USER_MIN - WOW64_BASE)) {
        return (u64)p32; /* ATOM / MAKEINTRESOURCE / ordinal */
    }

    if (p32 >= (u32)(WOW64_USER_MAX - WOW64_BASE)) {
        return ~0ull; /* non-canonical -> always rejected by uok() */
    }

    return WOW64_BASE + (u64)p32;
}

static u64 w64_ptr_strict(u32 p32)
{
    if (!p32) {
        return 0;
    }

    if (p32 < (u32)(WOW64_USER_MIN - WOW64_BASE) || p32 >= (u32)(WOW64_USER_MAX - WOW64_BASE)) {
        return ~0ull;
    }

    return WOW64_BASE + (u64)p32;
}

static u64 w64_wndproc_ptr(u32 proc32)
{
    if (IS_BUILTIN_PROC((u64)proc32)) {
        return (u64)proc32;
    }

    return w64_ptr_strict(proc32);
}

static u64 w64_handle(u32 h32)
{
    /* Sign-extend pseudo-handles (-16..-1: H_PROCESS, H_THREAD, HWND_*, STD_*_HANDLE)
       and predefined registry root keys (HKEY_CLASSES_ROOT 0x80000000 .. 0x8000000F). */
    if (h32 >= 0xFFFFFFF0u || (h32 & 0xFFFFFFF0u) == HKEY_CLASSES_ROOT) {
        return (u64)(i64)(i32)h32;
    }

    return (u64)h32;
}

/* Reentrancy-safe per-thread scratch in TEB32 [0x1200, 0x1F40):
   depth 0 gets [0x1200, 0x1640) (1088 B, fits Module32FirstW),
   nested callback depths 1..3 get dedicated 768 B windows [0x1640..0x1F40). */
static u64 w64_scratch(u64 off, u64 size)
{
    u32 depth = g_thread ? g_thread->cb_depth : 0;
    u64 base_off, cap;

    if (depth == 0) {
        base_off = TEB32_WOW64_SCRATCH;
        cap = 0x440ull; /* 1088 bytes */
    } else if (depth <= 3) {
        base_off = TEB32_WOW64_SCRATCH + 0x440ull + (u64)(depth - 1) * 0x300ull;
        cap = 0x300ull; /* 768 bytes per nested level */
    } else {
        return 0;
    }

    if (off > cap || size > cap - off) {
        return 0;
    }

    u64 va = proc_teb() + base_off + off;
    if (!uok(va, size, 1)) {
        return 0;
    }

    return va;
}

/* Stage a 12-byte SECURITY_ATTRIBUTES32 into a 24-byte SECURITY_ATTRIBUTES64. */
static u64 stage_sa(u32 sa32, u64 scratch_off, int *bad_out)
{
    *bad_out = 0;

    if (!sa32) {
        return 0;
    }

    u64 src = w64_ptr_strict(sa32);
    if (!uok(src, 12, 0)) {
        *bad_out = 1;
        return 0;
    }

    u64 dst = w64_scratch(scratch_off, sizeof(WinSecurityAttributes));
    if (!dst) {
        *bad_out = 1;
        return 0;
    }

    u32 *s = (u32 *)src;
    memset((void *)dst, 0, sizeof(WinSecurityAttributes));
    *(u32 *)(dst + 0) = (u32)sizeof(WinSecurityAttributes);
    *(u64 *)(dst + 8) = w64_ptr_strict(s[1]);
    *(u32 *)(dst + 16) = s[2];
    return dst;
}

/* Stage a 20-byte OVERLAPPED32 into a 32-byte OVERLAPPED64. */
static u64 stage_ov_in(u32 ov32, u64 scratch_off, int *bad_out)
{
    *bad_out = 0;

    if (!ov32) {
        return 0;
    }

    u64 src = w64_ptr_strict(ov32);
    if (!uok(src, sizeof(WinOverlapped32), 1)) {
        *bad_out = 1;
        return 0;
    }

    u64 dst = w64_scratch(scratch_off, sizeof(WinOverlapped));
    if (!dst) {
        *bad_out = 1;
        return 0;
    }

    const u32 *s = (const u32 *)src;
    *(u64 *)(dst + 0) = s[0];
    *(u64 *)(dst + 8) = s[1];
    *(u32 *)(dst + 16) = s[2];
    *(u32 *)(dst + 20) = s[3];
    *(u64 *)(dst + 24) = w64_handle(s[4]);
    return dst;
}

static void stage_ov_out(u32 ov32, u64 dst)
{
    if (!ov32 || !dst) {
        return;
    }

    u64 src = w64_ptr_strict(ov32);
    if (!uok(src, sizeof(WinOverlapped32), 1)) {
        return;
    }

    u32 *s = (u32 *)src;
    s[0] = (u32) * (const u64 *)(dst + 0);
    s[1] = (u32) * (const u64 *)(dst + 8);
}

/* --------------------------------------------------- custom Win32 thunks */

static u64 w64_get_startup_info(const u32 *r, SysFn orig, const char *name)
{
    (void)orig;
    (void)name;
    u64 dst = w64_ptr_strict(r[0]);
    u8 si[sizeof(WinStartupInfo32)];
    memset(si, 0, sizeof si);
    *(u32 *)si = sizeof si;

    if (!uput(dst, si, sizeof si)) {
        return fail(ERROR_NOACCESS);
    }

    return 0;
}

/* CreateProcessA/W(app, cmd, pa, ta, inherit, flags, env, cwd, si32, pi32) */
static u64 w64_create_process(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[12];
    memset(a, 0, sizeof a);
    a[0] = w64_ptr_strict(r[0]);
    a[1] = w64_ptr_strict(r[1]);
    a[4] = r[4];
    a[5] = r[5] & ~EXTENDED_STARTUPINFO_PRESENT; /* strip x64 attr list */
    a[6] = w64_ptr_strict(r[6]);
    a[7] = w64_ptr_strict(r[7]);
    u64 si64 = w64_scratch(0, sizeof(WinStartupInfo));

    u64 pi64 = w64_scratch(128, sizeof(WinProcessInfo));
    if (!si64 || !pi64) {
        return fail(ERROR_NOACCESS);
    }

    memset((void *)si64, 0, sizeof(WinStartupInfo));
    *(u32 *)si64 = (u32)sizeof(WinStartupInfo);

    if (r[8]) {
        u64 si32 = w64_ptr_strict(r[8]);
        if (!uok(si32, sizeof(WinStartupInfo32), 0)) {
            return fail(ERROR_NOACCESS);
        }

        u32 flags = *(const u32 *)(si32 + 44);
        *(u32 *)(si64 + 60) = flags;

        if (flags & STARTF_USESTDHANDLES) {
            *(u64 *)(si64 + 80) = w64_handle(*(const u32 *)(si32 + 56));
            *(u64 *)(si64 + 88) = w64_handle(*(const u32 *)(si32 + 60));
            *(u64 *)(si64 + 96) = w64_handle(*(const u32 *)(si32 + 64));
        }

        a[8] = si64;
    }

    u64 pi32 = w64_ptr_strict(r[9]);
    if (pi32 && !uok(pi32, sizeof(WinProcessInfo32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    a[9] = pi32 ? pi64 : 0;

    u64 ret = orig(a);
    if (ret && pi32 && uok(pi32, sizeof(WinProcessInfo32), 1)) {
        u32 *out = (u32 *)pi32;
        out[0] = (u32) * (const u64 *)(pi64 + 0);
        out[1] = (u32) * (const u64 *)(pi64 + 8);
        out[2] = *(const u32 *)(pi64 + 16);
        out[3] = *(const u32 *)(pi64 + 20);
    }

    return ret;
}

static u64 w64_get_system_info(const u32 *r, SysFn orig, const char *name)
{
    (void)orig;

    u64 dst = w64_ptr_strict(r[0]);
    if (!uok(dst, sizeof(WinSystemInfo32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    int is_native = !kstrcmp(name, "GetNativeSystemInfo");
    int cpuid_r[4];
    __cpuid(cpuid_r, 1);
    u8 si[sizeof(WinSystemInfo32)];
    memset(si, 0, sizeof si);
    *(u16 *)(si + 0) = is_native ? PROCESSOR_ARCHITECTURE_AMD64 : PROCESSOR_ARCHITECTURE_INTEL;
    *(u32 *)(si + 4) = PAGE_SIZE;
    *(u32 *)(si + 8) = (u32)(WOW64_USER_MIN - WOW64_BASE);
    *(u32 *)(si + 12) = (u32)(WOW64_USER_MAX - WOW64_BASE - 1);
    *(u32 *)(si + 16) = cpu_count() >= 32 ? 0xFFFFFFFFu : ((1u << cpu_count()) - 1u);
    *(u32 *)(si + 20) = (u32)cpu_count();
    *(u32 *)(si + 24) = is_native ? PROCESSOR_AMD_X8664 : PROCESSOR_INTEL_PENTIUM;
    *(u32 *)(si + 28) = 0x10000u;
    *(u16 *)(si + 32) = (u16)((cpuid_r[0] >> 8) & 15);
    *(u16 *)(si + 34) = (u16)(((cpuid_r[0] >> 4) & 15) << 8 | (cpuid_r[0] & 15));
    memcpy((void *)dst, si, sizeof si);
    return 0;
}

static u64 w64_global_memory_status(const u32 *r, SysFn orig, const char *name)
{
    (void)orig;
    (void)name;

    u64 dst = w64_ptr_strict(r[0]);
    if (!uok(dst, 32, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 total = mm_total_pages() * PAGE_SIZE, avail = mm_free_pages() * PAGE_SIZE;
    u64 commit = mm_charged_pages() * PAGE_SIZE;
    u64 avail_pf = avail > commit ? avail - commit : 0;
    u64 cap = 0x7FFFFFFFull;
    u32 d[8];
    d[0] = 32;
    d[1] = (u32)((total - avail) * 100 / (total ? total : 1));
    d[2] = (u32)(total > cap ? cap : total);
    d[3] = (u32)(avail > cap ? cap : avail);
    d[4] = (u32)(total > cap ? cap : total);
    d[5] = (u32)(avail_pf > cap ? cap : avail_pf);
    d[6] = (u32)(VALLOC_END - VALLOC_BASE);
    d[7] = (u32)(VALLOC_END - g_valloc_next);
    memcpy((void *)dst, d, sizeof d);
    return 0;
}

static u64 w64_virtual_query(const u32 *r, SysFn orig, const char *name)
{
    int is_ex = !kstrcmp(name, "VirtualQueryEx");
    u32 addr32 = is_ex ? r[1] : r[0];
    u32 buf32 = is_ex ? r[2] : r[1];

    u32 len32 = is_ex ? r[3] : r[2];
    if (len32 < (u32)sizeof(WinMemoryBasicInfo32)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 dst = w64_ptr_strict(buf32);
    if (!uok(dst, sizeof(WinMemoryBasicInfo32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 mbi64 = w64_scratch(0, sizeof(WinMemoryBasicInfo));
    if (!mbi64) {
        return fail(ERROR_NOACCESS);
    }

    u64 a[4] = {0, 0, 0, 0};

    if (is_ex) {
        a[0] = w64_handle(r[0]);
        a[1] = WOW64_BASE + (u64)addr32;
        a[2] = mbi64;
        a[3] = sizeof(WinMemoryBasicInfo);
    } else {
        a[0] = WOW64_BASE + (u64)addr32;
        a[1] = mbi64;
        a[2] = sizeof(WinMemoryBasicInfo);
    }

    u64 ret = orig(a);
    if (!ret || !uok(dst, sizeof(WinMemoryBasicInfo32), 1)) {
        return 0;
    }

    u32 mbi32[7];
    mbi32[0] = (u32) * (const u64 *)(mbi64 + 0);  /* BaseAddress */
    mbi32[1] = (u32) * (const u64 *)(mbi64 + 8);  /* AllocationBase */
    mbi32[2] = *(const u32 *)(mbi64 + 16);        /* AllocationProtect */
    mbi32[3] = (u32) * (const u64 *)(mbi64 + 24); /* RegionSize */
    mbi32[4] = *(const u32 *)(mbi64 + 32);        /* State */
    mbi32[5] = *(const u32 *)(mbi64 + 36);        /* Protect */
    mbi32[6] = *(const u32 *)(mbi64 + 40);        /* Type */
    memcpy((void *)dst, mbi32, sizeof mbi32);
    return sizeof(WinMemoryBasicInfo32);
}

static u64 w64_get_proc_affinity(const u32 *r, SysFn orig, const char *name)
{
    (void)orig;
    (void)name;

    if (w64_handle(r[0]) != H_PROCESS) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 p1 = w64_ptr_strict(r[1]), p2 = w64_ptr_strict(r[2]);
    if (!uok(p1, 4, 1) || !uok(p2, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 mask = cpu_count() >= 32 ? 0xFFFFFFFFu : ((1u << cpu_count()) - 1u);
    *(u32 *)p1 = mask;
    *(u32 *)p2 = mask;
    return 1;
}

static u64 w64_get_process_heaps(const u32 *r, SysFn orig, const char *name)
{
    (void)orig;
    (void)name;

    u32 n = r[0];
    if (n > 0) {
        u64 dst = w64_ptr_strict(r[1]);
        if (!dst || !uok(dst, 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)dst = (u32)HEAP_BASE;
    }

    return 1;
}

static u64 w64_get_mod_handle_ex(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 out32 = w64_ptr_strict(r[2]);
    if (!uok(out32, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 sc = w64_scratch(0, 8);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)sc = 0;
    u64 a[3] = {r[0], w64_ptr(r[1]), sc};
    u64 ret = orig(a);

    if (uok(out32, 4, 1)) {
        *(u32 *)out32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

static u64 w64_rw_file(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    int bad = 0;
    u64 ov64 = stage_ov_in(r[4], 0, &bad);

    if (bad) {
        return fail(ERROR_NOACCESS);
    }

    u64 a[5] = {w64_handle(r[0]), w64_ptr_strict(r[1]), r[2], w64_ptr_strict(r[3]), ov64};
    u64 ret = orig(a);

    if (ov64) {
        stage_ov_out(r[4], ov64);
    }

    return ret;
}

static u64 w64_create_file(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    int bad = 0;
    u64 sa64 = stage_sa(r[3], 0, &bad);

    if (bad) {
        return fail_h(ERROR_NOACCESS);
    }

    u64 a[7] = {w64_ptr_strict(r[0]), r[1], r[2], sa64, r[4], r[5], w64_handle(r[6])};
    return orig(a);
}

static u64 w64_create_dir(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    int bad = 0;
    u64 sa64 = stage_sa(r[1], 0, &bad);

    if (bad) {
        return fail(ERROR_NOACCESS);
    }

    u64 a[2] = {w64_ptr_strict(r[0]), sa64};
    return orig(a);
}

static u64 w64_create_file_mapping(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    int bad = 0;
    u64 sa64 = stage_sa(r[1], 0, &bad);

    if (bad) {
        return fail(ERROR_NOACCESS);
    }

    u64 a[6] = {w64_handle(r[0]), sa64, r[2], r[3], r[4], w64_ptr_strict(r[5])};
    return orig(a);
}

static u64 w64_set_file_pointer_ex(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 dist = (u64)r[1] | ((u64)r[2] << 32);
    u64 a[4] = {w64_handle(r[0]), dist, w64_ptr_strict(r[3]), r[4]};
    return orig(a);
}

static u64 w64_create_pipe(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 pr32 = w64_ptr_strict(r[0]), pw32 = w64_ptr_strict(r[1]);
    if (!uok(pr32, 4, 1) || !uok(pw32, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    int bad = 0;
    u64 sa64 = stage_sa(r[2], 32, &bad);

    if (bad) {
        return fail(ERROR_NOACCESS);
    }

    u64 hr64 = w64_scratch(0, 8), hw64 = w64_scratch(8, 8);
    if (!hr64 || !hw64) {
        return fail(ERROR_NOACCESS);
    }

    u64 a[4] = {hr64, hw64, sa64, r[3]};

    u64 ret = orig(a);
    if (ret) {
        if (uok(pr32, 4, 1)) {
            *(u32 *)pr32 = (u32) * (const u64 *)hr64;
        }

        if (uok(pw32, 4, 1)) {
            *(u32 *)pw32 = (u32) * (const u64 *)hw64;
        }
    }

    return ret;
}

static u64 w64_duplicate_handle(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 out32 = w64_ptr_strict(r[3]);
    if (out32 && !uok(out32, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 sc = w64_scratch(0, 8);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    u64 a[7] = {
        w64_handle(r[0]), w64_handle(r[1]), w64_handle(r[2]), out32 ? sc : 0, r[4], r[5], r[6]};

    u64 ret = orig(a);
    if (ret && out32 && uok(out32, 4, 1)) {
        *(u32 *)out32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

static u64 w64_create_thread(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    int bad = 0;
    u64 sa64 = stage_sa(r[0], 0, &bad);

    if (bad) {
        return fail(ERROR_NOACCESS);
    }

    /* lpStartAddress (r[2]) is a 32-bit code pointer; lpParameter (r[3]) is passed raw! */
    u64 a[6] = {sa64, r[1], w64_ptr_strict(r[2]), (u64)r[3], r[4], w64_ptr_strict(r[5])};
    return orig(a);
}

static u64 w64_create_sync_sa(const u32 *r, SysFn orig, const char *name)
{
    int bad = 0;
    u64 sa64 = stage_sa(r[0], 0, &bad);

    if (bad) {
        return fail(ERROR_NOACCESS);
    }

    u64 a[6] = {sa64, r[1], r[2], r[3], r[4], r[5]};

    if (!kstrcmp(name, "CreateEventA") || !kstrcmp(name, "CreateEventW") ||
        !kstrcmp(name, "CreateSemaphoreA") || !kstrcmp(name, "CreateSemaphoreW") ||
        !kstrcmp(name, "CreateSemaphoreExA") || !kstrcmp(name, "CreateSemaphoreExW")) {
        a[3] = w64_ptr_strict(r[3]);
    } else if (!kstrcmp(name, "CreateMutexA") || !kstrcmp(name, "CreateMutexW") ||
               !kstrcmp(name, "CreateWaitableTimerA") || !kstrcmp(name, "CreateWaitableTimerW")) {
        a[2] = w64_ptr_strict(r[2]);
    } else {
        /* CreateEventEx*, CreateMutexEx*, CreateWaitableTimerExW: (sa, name, flags, access) */
        a[1] = w64_ptr_strict(r[1]);
    }

    return orig(a);
}

static u64 w64_wait_multiple(const u32 *r, SysFn orig, const char *name)
{
    u32 n = r[0];
    if (!n || n > MAXIMUM_WAIT_OBJECTS) {
        w32_set_err(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }

    u64 src = w64_ptr_strict(r[1]);
    if (!uok(src, 4ull * n, 0)) {
        w32_set_err(ERROR_NOACCESS);
        return WAIT_FAILED;
    }

    u64 hs64 = w64_scratch(0, 8ull * n);
    if (!hs64) {
        w32_set_err(ERROR_NOACCESS);
        return WAIT_FAILED;
    }

    const u32 *h32 = (const u32 *)src;
    u64 *h64 = (u64 *)hs64;
    for (u32 i = 0; i < n; i++) {
        h64[i] = w64_handle(h32[i]);
    }
    u64 a[5] = {n, hs64, r[2], r[3], r[4]};
    (void)name;
    return orig(a);
}

static u64 w64_reg_open_create(const u32 *r, SysFn orig, const char *name)
{
    int is_create = !kstrcmp(name, "RegCreateKeyExA") || !kstrcmp(name, "RegCreateKeyExW");
    int is_legacy = !kstrcmp(name, "RegCreateKeyW") || !kstrcmp(name, "RegCreateKeyA") ||
                    !kstrcmp(name, "RegOpenKeyW") || !kstrcmp(name, "RegOpenKeyA");
    u32 phk_idx = is_create ? 7u : (is_legacy ? 2u : 4u);

    u64 out32 = w64_ptr_strict(r[phk_idx]);
    if (!out32 || !uok(out32, 4, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    u64 sc = w64_scratch(0, 8);
    if (!sc) {
        return ERROR_INVALID_PARAMETER;
    }

    *(u64 *)sc = 0;
    u64 a[9];
    memset(a, 0, sizeof a);
    a[0] = w64_handle(r[0]);
    a[1] = w64_ptr_strict(r[1]);

    if (is_create) {
        a[2] = r[2];
        a[3] = w64_ptr_strict(r[3]);
        a[4] = r[4];
        a[5] = r[5];
        int bad = 0;
        a[6] = stage_sa(r[6], 16, &bad);

        if (bad) {
            return ERROR_INVALID_PARAMETER;
        }

        a[7] = sc;
        a[8] = w64_ptr_strict(r[8]);
    } else if (is_legacy) {
        a[2] = sc;
    } else {
        a[2] = r[2];
        a[3] = r[3];
        a[4] = sc;
    }

    u64 ret = orig(a);
    if (ret == 0 && uok(out32, 4, 1)) {
        *(u32 *)out32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

static u64 w64_register_class(const u32 *r, SysFn orig, const char *name)
{
    int is_ex = !kstrcmp(name, "RegisterClassExA") || !kstrcmp(name, "RegisterClassExW");
    u64 src = w64_ptr_strict(r[0]);

    u32 sz32 = is_ex ? (u32)sizeof(WinWndClassEx32) : 40u;
    if (!uok(src, sz32, 0)) {
        return fail(ERROR_NOACCESS);
    }

    u64 dst = w64_scratch(0, sizeof(WinWndClassEx));
    if (!dst) {
        return fail(ERROR_NOACCESS);
    }

    const u32 *s = (const u32 *)src;
    u64 *q = (u64 *)dst;
    memset(q, 0, sizeof(WinWndClassEx));

    if (is_ex) {
        /* WNDCLASSEX32: 0 cbSize, 1 style, 2 lpfnWndProc, 3 cbClsExtra, 4 cbWndExtra,
           5 hInstance, 6 hIcon, 7 hCursor, 8 hbrBackground, 9 lpszMenuName, 10 lpszClassName, 11
           hIconSm */
        q[0] = (u64)sizeof(WinWndClassEx) | ((u64)s[1] << 32);
        q[1] = w64_wndproc_ptr(s[2]);
        q[2] = (u64)s[3] | ((u64)s[4] << 32);
        q[3] = w64_ptr(s[5]);
        q[4] = (u64)s[6];
        q[5] = (u64)s[7];
        q[6] = (u64)s[8];
        q[7] = w64_ptr(s[9]);
        q[8] = w64_ptr(s[10]);
        q[9] = (u64)s[11];
    } else {
        /* WNDCLASS32: 0 style, 1 lpfnWndProc, 2 cbClsExtra, 3 cbWndExtra,
           4 hInstance, 5 hIcon, 6 hCursor, 7 hbrBackground, 8 lpszMenuName, 9 lpszClassName */
        q[0] = (u64)s[0];
        q[1] = w64_wndproc_ptr(s[1]);
        q[2] = (u64)s[2] | ((u64)s[3] << 32);
        q[3] = w64_ptr(s[4]);
        q[4] = (u64)s[5];
        q[5] = (u64)s[6];
        q[6] = (u64)s[7];
        q[7] = w64_ptr(s[8]);
        q[8] = w64_ptr(s[9]);
    }

    u64 a[1] = {dst};
    return orig(a);
}

static u64 w64_get_peek_msg(const u32 *r, SysFn orig, const char *name)
{
    int is_peek = !kstrcmp(name, "PeekMessageA") || !kstrcmp(name, "PeekMessageW");

    u64 dst32 = w64_ptr_strict(r[0]);
    if (!uok(dst32, sizeof(WinMsg32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 m64 = w64_scratch(0, sizeof(WinMsg));
    if (!m64) {
        return fail(ERROR_NOACCESS);
    }

    u64 a[5] = {m64, w64_handle(r[1]), r[2], r[3], is_peek ? r[4] : 0};

    u64 ret = orig(a);
    if ((i64)ret != -1 && (is_peek ? ret != 0 : 1) && uok(dst32, sizeof(WinMsg32), 1)) {
        /* Copy MSG64 -> MSG32 (28 B): hwnd, message, wParam, lParam, time, pt.x, pt.y */
        u32 *m32 = (u32 *)dst32;
        m32[0] = (u32) * (const u64 *)(m64 + 0);
        m32[1] = *(const u32 *)(m64 + 8);
        m32[2] = (u32) * (const u64 *)(m64 + 16);
        m32[3] = (u32) * (const u64 *)(m64 + 24);
        m32[4] = *(const u32 *)(m64 + 32);
        m32[5] = *(const u32 *)(m64 + 36);
        m32[6] = *(const u32 *)(m64 + 40);
    }

    return ret;
}

static u64 w64_trans_dispatch_msg(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 src32 = w64_ptr_strict(r[0]);
    if (!uok(src32, sizeof(WinMsg32), 0)) {
        return 0;
    }

    u64 m64 = w64_scratch(0, sizeof(WinMsg));
    if (!m64) {
        return 0;
    }

    const u32 *m32 = (const u32 *)src32;
    memset((void *)m64, 0, sizeof(WinMsg));
    *(u64 *)(m64 + 0) = (u64)m32[0];
    *(u32 *)(m64 + 8) = m32[1];
    *(u64 *)(m64 + 16) = (u64)m32[2];
    *(u64 *)(m64 + 24) = (u64)m32[3];
    *(u32 *)(m64 + 32) = m32[4];
    *(u32 *)(m64 + 36) = m32[5];
    *(u32 *)(m64 + 40) = m32[6];
    u64 a[1] = {m64};
    return orig(a);
}

static u64 w64_stage_msg32(u32 message32_address)
{
    u64 source_address = w64_ptr_strict(message32_address);
    if (!uok(source_address, sizeof(WinMsg32), 0)) {
        return 0;
    }

    u64 msg_va = w64_scratch(0, sizeof(WinMsg));
    if (!msg_va) {
        return 0;
    }

    WinMsg32 msg32;
    memcpy(&msg32, (const void *)source_address, sizeof msg32);

    WinMsg *msg64 = (WinMsg *)msg_va;
    memset(msg64, 0, sizeof *msg64);
    msg64->hwnd = w64_handle(msg32.hwnd);
    msg64->message = msg32.message;
    msg64->wparam = (u64)msg32.wparam;
    msg64->lparam = (u64)msg32.lparam;
    msg64->time = msg32.time;
    msg64->pt = msg32.pt;
    return msg_va;
}

static u64 w64_is_dialog_message(const u32 *raw, SysFn original, const char *name)
{
    (void)name;

    u64 msg_va = w64_stage_msg32(raw[1]);
    if (!msg_va) {
        return 0;
    }

    u64 args[2] = {w64_handle(raw[0]), msg_va};
    return original(args);
}

static u64 w64_translate_accelerator(const u32 *raw, SysFn original, const char *name)
{
    (void)name;

    u64 msg_va = w64_stage_msg32(raw[2]);
    if (!msg_va) {
        return 0;
    }

    u64 args[3] = {w64_handle(raw[0]), (u64)raw[1], msg_va};
    return original(args);
}

static u64 w64_browse_for_folder(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;

    u64 src_va = w64_ptr_strict(raw[0]);
    if (!uok(src_va, sizeof(WinBrowseInfo32), 0)) {
        return 0;
    }

    u64 dst_va = w64_scratch(0, sizeof(WinBrowseInfoW));
    if (!dst_va) {
        return 0;
    }

    WinBrowseInfo32 info32;
    memcpy(&info32, (const void *)src_va, sizeof info32);

    if (info32.callback != 0) {
        return fail(ERROR_CALL_NOT_IMPLEMENTED);
    }

    WinBrowseInfoW *info64 = (WinBrowseInfoW *)dst_va;
    memset(info64, 0, sizeof *info64);
    info64->hwnd_owner = w64_handle(info32.hwnd_owner);
    info64->pidl_root = w64_ptr_strict(info32.pidl_root);
    info64->display_name = w64_ptr_strict(info32.display_name);
    info64->title = w64_ptr_strict(info32.title);
    info64->flags = info32.flags;
    info64->callback = w64_ptr_strict(info32.callback);
    info64->lparam = (u64)info32.lparam;
    info64->image = info32.image;

    u64 args[1] = {dst_va};
    return orig(args);
}

static u64 w64_begin_paint(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 ps32 = w64_ptr_strict(r[1]);
    if (!uok(ps32, sizeof(WinPaintStruct32), 1)) {
        return 0;
    }

    u64 ps64 = w64_scratch(0, sizeof(WinPaintStruct));
    if (!ps64) {
        return 0;
    }

    u64 a[2] = {w64_handle(r[0]), ps64};

    u64 hdc = orig(a);
    if (hdc && uok(ps32, sizeof(WinPaintStruct32), 1)) {
        *(u32 *)(ps32 + 0) = (u32) * (const u64 *)(ps64 + 0);     /* hdc (4B vs 8B) */
        memcpy((void *)(ps32 + 4), (const void *)(ps64 + 8), 60); /* fErase..rgbReserved */
    }

    return hdc;
}

static u64 w64_end_paint(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 ps32 = w64_ptr_strict(r[1]);
    if (!uok(ps32, sizeof(WinPaintStruct32), 0)) {
        return 0;
    }

    u64 ps64 = w64_scratch(0, sizeof(WinPaintStruct));
    if (!ps64) {
        return 0;
    }

    memset((void *)ps64, 0, sizeof(WinPaintStruct));
    *(u64 *)(ps64 + 0) = (u64) * (const u32 *)(ps32 + 0);
    memcpy((void *)(ps64 + 8), (const void *)(ps32 + 4), 60);
    u64 a[2] = {w64_handle(r[0]), ps64};
    return orig(a);
}

static u64 w64_create_window_ex(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    /* (exStyle, className, windowName, style, x, y, w, h, parent, menu, hInst, lpParam) */
    u64 a[12] = {r[0],
                 w64_ptr(r[1]),
                 w64_ptr_strict(r[2]),
                 r[3],
                 (u64)(i64)(i32)r[4],
                 (u64)(i64)(i32)r[5],
                 (u64)(i64)(i32)r[6],
                 (u64)(i64)(i32)r[7],
                 w64_handle(r[8]),
                 (u64)r[9],
                 w64_ptr(r[10]),
                 (u64)r[11]};
    return orig(a);
}

static u64 w64_set_window_long(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    /* If GWL_WNDPROC (-4), translate 32-bit callback address -> WOW64_BASE + fn32. */
    i32 idx = (i32)r[1];
    u64 val = (idx == GWLP_WNDPROC) ? w64_wndproc_ptr(r[2]) : (u64)r[2];
    u64 a[3] = {w64_handle(r[0]), (u64)(i64)idx, val};
    return orig(a);
}

static u64 w64_create_dib_section(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    /* (hdc, pbmi, usage, ppvBits, hSection, offset) */
    u64 ppv32 = w64_ptr_strict(r[3]);
    if (ppv32 && !uok(ppv32, 4, 1)) {
        return 0;
    }

    u64 sc = w64_scratch(0, 8);
    if (!sc) {
        return 0;
    }

    u64 a[6] = {(u64)r[0], w64_ptr_strict(r[1]), r[2], ppv32 ? sc : 0, w64_handle(r[4]), r[5]};

    u64 ret = orig(a);
    if (ret && ppv32 && uok(ppv32, 4, 1)) {
        *(u32 *)ppv32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

static u64 w64_get_object(const u32 *r, SysFn orig, const char *name)
{
    /* BITMAP32 (24 B) vs BITMAP64 (32 B): bmBits is at +20 (4B) vs +24 (8B).
       LOGBRUSH32 (12 B) vs LOGBRUSH64 (16 B): lbHatch is ULONG_PTR at +8. */
    (void)name;
    u64 a[3] = {(u64)r[0], r[1], w64_ptr_strict(r[2])};

    if (r[2] && r[1] == 24) {
        u64 sc = w64_scratch(0, sizeof(WinBitmap));
        if (!sc) {
            return 0;
        }

        u64 b[3] = {(u64)r[0], sizeof(WinBitmap), sc};

        u64 got = orig(b);
        if (got == sizeof(WinBitmap) && uok(a[2], 24, 1)) {
            memcpy((void *)a[2], (const void *)sc, 20);
            *(u32 *)(a[2] + 20) = (u32) * (const u64 *)(sc + 24);
            return 24;
        }
    }

    if (r[2] && r[1] == 12) {
        u64 sc = w64_scratch(0, sizeof(WinLogBrush));
        if (!sc) {
            return 0;
        }

        u64 b[3] = {(u64)r[0], sizeof(WinLogBrush), sc};

        u64 got = orig(b);
        if (got == sizeof(WinLogBrush) && uok(a[2], 12, 1)) {
            memcpy((void *)a[2], (const void *)sc, 8);
            *(u32 *)(a[2] + 8) = (u32) * (const u64 *)(sc + 8);
            return 12;
        }
    }

    return orig(a);
}

static u64 w64_set_timer(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[4] = {w64_handle(r[0]), r[1], r[2], w64_ptr_strict(r[3])};
    return orig(a);
}

static u64 w64_enum_windows(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    /* EnumWindows(lpEnumFunc, lParam): lParam passed raw! */
    u64 a[2] = {w64_ptr_strict(r[0]), (u64)r[1]};
    return orig(a);
}

static u64 w64_proc32_entry(const u32 *r, SysFn orig, const char *name)
{
    int wide = !kstrcmp(name, "Process32FirstW") || !kstrcmp(name, "Process32NextW");
    u32 sz32 = wide ? (u32)sizeof(WinProcessEntry32W_x86) : (u32)sizeof(WinProcessEntry32A_x86);
    u32 sz64 = wide ? (u32)sizeof(WinProcessEntry32W) : (u32)sizeof(WinProcessEntry32A);

    u64 dst32 = w64_ptr_strict(r[1]);
    if (!uok(dst32, sz32, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (*(const u32 *)dst32 < sz32) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 sc = w64_scratch(0, sz64);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    *(u32 *)sc = sz64;
    u64 a[2] = {w64_handle(r[0]), sc};

    u64 ret = orig(a);
    if (!ret || !uok(dst32, sz32, 1)) {
        return 0;
    }

    u8 *o = (u8 *)dst32;
    const u8 *s = (const u8 *)sc;
    memset(o, 0, sz32);
    *(u32 *)(o + 0) = sz32;
    *(u32 *)(o + 8) = *(const u32 *)(s + 8);                /* th32ProcessID */
    *(u32 *)(o + 20) = *(const u32 *)(s + 28);              /* cntThreads */
    *(u32 *)(o + 24) = *(const u32 *)(s + 32);              /* th32ParentProcessID */
    memcpy(o + 36, s + 44, wide ? MAX_PATH * 2 : MAX_PATH); /* szExeFile */
    return 1;
}

static u64 w64_mod32_entry(const u32 *r, SysFn orig, const char *name)
{
    int wide = !kstrcmp(name, "Module32FirstW") || !kstrcmp(name, "Module32NextW");
    u32 sz32 = wide ? 1064u : 548u;
    u32 sz64 = wide ? (u32)sizeof(WinModuleEntry32W) : (u32)sizeof(WinModuleEntry32);

    u64 dst32 = w64_ptr_strict(r[1]);
    if (!uok(dst32, sz32, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (*(const u32 *)dst32 < sz32) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 sc = w64_scratch(0, sz64);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    *(u32 *)sc = sz64;
    u64 a[2] = {w64_handle(r[0]), sc};

    u64 ret = orig(a);
    if (!ret || !uok(dst32, sz32, 1)) {
        return 0;
    }

    u8 *o = (u8 *)dst32;
    const u8 *s = (const u8 *)sc;
    memset(o, 0, sz32);
    *(u32 *)(o + 0x00) = sz32;
    *(u32 *)(o + 0x04) = *(const u32 *)(s + 0x04);
    *(u32 *)(o + 0x08) = *(const u32 *)(s + 0x08);
    *(u32 *)(o + 0x0C) = *(const u32 *)(s + 0x0C);
    *(u32 *)(o + 0x10) = *(const u32 *)(s + 0x10);
    *(u32 *)(o + 0x14) = (u32) * (const u64 *)(s + 0x18); /* modBaseAddr */
    *(u32 *)(o + 0x18) = *(const u32 *)(s + 0x20);        /* modBaseSize */
    *(u32 *)(o + 0x1C) = (u32) * (const u64 *)(s + 0x28); /* hModule */
    memcpy(o + 0x20, s + WIN_OFF(WinModuleEntry32W, module),
           wide ? ((MAX_MODULE_NAME32 + 1) * 2 + MAX_PATH * 2)
                : ((MAX_MODULE_NAME32 + 1) + MAX_PATH));
    return 1;
}

static u64 w64_get_exit_code_thread(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[2] = {w64_handle(r[0]), w64_ptr_strict(r[1])};
    return orig(a);
}

enum {
    W64_WSPRINTF_FMT_CAP = 256,
    W64_WSPRINTF_ARGS_CAP = 16,
    W64_WSPRINTF_MAX_DST_ARGS = 10,
    W64_WSPRINTF_MAX_SRC_ARGS = 12,
};

static int w64_wsprintf_copy_format(u64 fmt_va, int wide, u16 *fmt_wide, usize fmt_cap,
                                    u64 *scratch_out)
{
    char fmt_ansi[W64_WSPRINTF_FMT_CAP];
    usize fmt_len = 0;
    int got_nul = 0;

    if (wide) {
        while (fmt_len < fmt_cap) {
            if (!uok(fmt_va + fmt_len * sizeof(u16), sizeof(u16), 0)) {
                return 0;
            }

            u16 ch = *(const u16 *)(fmt_va + fmt_len * sizeof(u16));
            fmt_wide[fmt_len] = ch;

            if (!ch) {
                got_nul = 1;
                break;
            }

            fmt_len++;
        }
    } else {
        i64 ansi_len = w32_ucopy(fmt_va, 0, fmt_ansi, sizeof fmt_ansi);
        if (ansi_len >= 0 && (usize)ansi_len < fmt_cap) {
            fmt_len = (usize)ansi_len;
            for (usize index = 0; index <= fmt_len; index++) {
                fmt_wide[index] = (u8)fmt_ansi[index];
            }
            got_nul = 1;
        }
    }

    if (!got_nul) {
        return 0;
    }

    usize raw_bytes = (fmt_len + 1u) << wide;
    u64 fmt_scratch = w64_scratch(0, (u64)raw_bytes);

    if (!fmt_scratch) {
        return 0;
    }

    memcpy((void *)fmt_scratch, wide ? (const void *)fmt_wide : (const void *)fmt_ansi, raw_bytes);
    *scratch_out = fmt_scratch;
    return 1;
}

static int w64_wsprintf_stage_args(const u16 *fmt_wide, const u32 *raw, u64 *args)
{
    int src_idx = 2;
    int dst_idx = 2;

    for (usize i = 0; fmt_wide[i];) {
        if (fmt_wide[i] != '%') {
            i++;
            continue;
        }

        i++;

        while (fmt_wide[i] == '-' || fmt_wide[i] == '0' || fmt_wide[i] == '#') {
            i++;
        }

        while (fmt_wide[i] >= '0' && fmt_wide[i] <= '9') {
            i++;
        }

        if (fmt_wide[i] == '.') {
            i++;
            while (fmt_wide[i] >= '0' && fmt_wide[i] <= '9') {
                i++;
            }
        }

        int is_int64 = 0;

        if (fmt_wide[i] == 'h') {
            i++;
        } else if (fmt_wide[i] == 'l' || fmt_wide[i] == 'w') {
            i++;

            if (fmt_wide[i] == 'l') {
                is_int64 = 1;
                i++;
            }
        } else if (fmt_wide[i] == 'I' && fmt_wide[i + 1] == '6' && fmt_wide[i + 2] == '4') {
            is_int64 = 1;
            i += 3;
        }

        u16 spec = fmt_wide[i];
        if (!spec) {
            break;
        }

        i++;

        if (spec == 's' || spec == 'S') {
            if (dst_idx >= W64_WSPRINTF_MAX_DST_ARGS || src_idx >= W64_WSPRINTF_MAX_SRC_ARGS) {
                return 0;
            }

            args[dst_idx++] = w64_ptr_strict(raw[src_idx++]);
        } else if (spec == 'c' || spec == 'C' || spec == 'p') {
            if (dst_idx >= W64_WSPRINTF_MAX_DST_ARGS || src_idx >= W64_WSPRINTF_MAX_SRC_ARGS) {
                return 0;
            }

            args[dst_idx++] = (u64)raw[src_idx++];
        } else if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X') {
            if (is_int64) {
                if (dst_idx >= W64_WSPRINTF_MAX_DST_ARGS ||
                    src_idx + 2 > W64_WSPRINTF_MAX_SRC_ARGS) {
                    return 0;
                }

                args[dst_idx++] = (u64)raw[src_idx] | ((u64)raw[src_idx + 1] << 32);
                src_idx += 2;
            } else {
                if (dst_idx >= W64_WSPRINTF_MAX_DST_ARGS || src_idx >= W64_WSPRINTF_MAX_SRC_ARGS) {
                    return 0;
                }

                args[dst_idx++] = (u64)raw[src_idx++];
            }
        }

        /* '%' and unknown specifiers emit a literal character and consume no argument. */
    }

    return 1;
}

static u64 w64_wsprintf_common(const u32 *raw, SysFn orig, int wide)
{
    /* __cdecl varargs: wsprintfA/W(dst, fmt, ...). Copy the format string into scratch
       once to prevent TOCTOU, reject truncated formats, and mirror wsp_format()/wspw_format()
       specifier parsing (flags '-', '0', '#'; optional width/precision; h/l/w/ll/I64). */
    u64 dst_va = w64_ptr_strict(raw[0]);
    u64 fmt_va = w64_ptr_strict(raw[1]);

    if (!dst_va || !fmt_va) {
        return 0;
    }

    u16 fmt_wide[W64_WSPRINTF_FMT_CAP];
    u64 fmt_scratch = 0;

    if (!w64_wsprintf_copy_format(fmt_va, wide, fmt_wide, ARRAY_LEN(fmt_wide), &fmt_scratch)) {
        return 0;
    }

    u64 args[W64_WSPRINTF_ARGS_CAP];
    memset(args, 0, sizeof args);
    args[0] = dst_va;
    args[1] = fmt_scratch;

    if (!w64_wsprintf_stage_args(fmt_wide, raw, args)) {
        return 0;
    }

    return orig(args);
}

static u64 w64_wsprintf_a(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    return w64_wsprintf_common(raw, orig, 0);
}

static u64 w64_wsprintf_w(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    return w64_wsprintf_common(raw, orig, 1);
}

static u64 w64_msgbox_indirect(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;

    u64 src_va = w64_ptr_strict(raw[0]);
    if (!uok(src_va, sizeof(WinMsgBoxParams32), 0)) {
        return fail(ERROR_NOACCESS);
    }

    WinMsgBoxParams32 params32;
    memcpy(&params32, (const void *)src_va, sizeof params32);

    if (params32.cb_size < sizeof(WinMsgBoxParams32)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 dst_va = w64_scratch(0, sizeof(WinMsgBoxParams));
    if (!dst_va) {
        return fail(ERROR_NOACCESS);
    }

    WinMsgBoxParams *params64 = (WinMsgBoxParams *)dst_va;
    memset(params64, 0, sizeof *params64);
    params64->cb_size = (u32)sizeof(WinMsgBoxParams);
    params64->hwnd_owner = w64_handle(params32.hwnd_owner);
    params64->hinstance = w64_ptr(params32.hinstance);
    params64->text = w64_ptr(params32.text);
    params64->caption = w64_ptr(params32.caption);
    params64->style = params32.style;
    params64->icon = w64_ptr(params32.icon);
    params64->context_help_id = (u64)params32.context_help_id;
    params64->msg_box_callback = w64_ptr_strict(params32.msg_box_callback);
    params64->language_id = params32.language_id;

    u64 args[1] = {dst_va};
    return orig(args);
}

static u64 w64_get_full_path_name(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 fp_va = 0;

    if (r[3]) {
        fp_va = w64_scratch(0, 8);
        if (!fp_va) {
            return 0;
        }

        *(u64 *)fp_va = 0;
    }

    u64 a[4] = {w64_ptr_strict(r[0]), (u64)r[1], w64_ptr_strict(r[2]), fp_va};
    u64 ret = orig(a);

    if (r[3]) {
        u64 dst = w64_ptr_strict(r[3]);
        if (uok(dst, 4, 1)) {
            *(u32 *)dst = (u32)(*(u64 *)fp_va);
        }
    }

    return ret;
}

static u64 w64_search_path(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 fp_va = 0;

    if (r[5]) {
        fp_va = w64_scratch(0, 8);
        if (!fp_va) {
            return 0;
        }

        *(u64 *)fp_va = 0;
    }

    u64 a[6] = {w64_ptr_strict(r[0]), w64_ptr_strict(r[1]),
                w64_ptr_strict(r[2]), (u64)r[3],
                w64_ptr_strict(r[4]), fp_va};
    u64 ret = orig(a);

    if (r[5]) {
        u64 dst = w64_ptr_strict(r[5]);
        if (uok(dst, 4, 1)) {
            *(u32 *)dst = (u32)(*(u64 *)fp_va);
        }
    }

    return ret;
}

static int w64_msg_lparam_is_ptr(u32 msg)
{
    /* Only messages whose lParam points to a string or x86/x64-identical struct. */
    switch (msg) {
    case WM_SETTEXT:
    case WM_GETTEXT:
    case WM_GETMINMAXINFO:     /* all POINT/LONG fields: identical 40 B layout */
    case WM_WINDOWPOSCHANGING: /* WINDOWPOS32 handled via IS_WOW64 */
    case WM_WINDOWPOSCHANGED:  /* WINDOWPOS32 handled via IS_WOW64 */
    case WM_NCCALCSIZE:        /* leading RECT is identical 16 B layout */
    case EM_GETSEL:
    case EM_REPLACESEL:
    case LB_ADDSTRING:
    case LB_INSERTSTRING:
    case LB_GETTEXT:
    case LB_FINDSTRING:
    case LB_FINDSTRINGEXACT:
    case CB_ADDSTRING:
    case CB_INSERTSTRING:
    case CB_GETLBTEXT:
    case CB_FINDSTRING:
    case CB_FINDSTRINGEXACT:
    case CB_SELECTSTRING: return 1;
    default: return 0;
    }
}

static u64 w64_msg_call(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u32 msg = r[1];
    u64 wp = (msg == EM_GETSEL) ? w64_ptr_strict(r[2]) : (u64)r[2];
    u64 lp = w64_msg_lparam_is_ptr(msg) ? w64_ptr_strict(r[3]) : (u64)(i64)(i32)r[3];
    u64 a[4] = {w64_handle(r[0]), (u64)msg, wp, lp};
    return orig(a);
}

static u64 w64_send_dlg_item_msg(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    u32 msg = raw[2];
    u64 wparam = (msg == EM_GETSEL) ? w64_ptr_strict(raw[3]) : (u64)raw[3];
    u64 lparam = w64_msg_lparam_is_ptr(msg) ? w64_ptr_strict(raw[4]) : (u64)(i64)(i32)raw[4];
    u64 args[5] = {w64_handle(raw[0]), (u64)raw[1], (u64)msg, wparam, lparam};
    return orig(args);
}

static u64 w64_send_msg_timeout(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    u32 msg = raw[1];
    u64 wparam = (msg == EM_GETSEL) ? w64_ptr_strict(raw[2]) : (u64)raw[2];
    u64 lparam = w64_msg_lparam_is_ptr(msg) ? w64_ptr_strict(raw[3]) : (u64)(i64)(i32)raw[3];
    u64 out32_va = w64_ptr_strict(raw[6]);
    u64 res_scratch = 0;

    if (raw[6]) {
        if (!uok(out32_va, sizeof(u32), 1)) {
            return 0;
        }

        res_scratch = w64_scratch(0, sizeof(u64));
        if (!res_scratch) {
            return 0;
        }

        *(u64 *)res_scratch = 0;
    }

    u64 args[7] = {w64_handle(raw[0]), (u64)msg,    wparam,     lparam,
                   (u64)raw[4],        (u64)raw[5], res_scratch};

    u64 ret = orig(args);
    if (ret && raw[6] && uok(out32_va, sizeof(u32), 1)) {
        *(u32 *)out32_va = (u32)(*(const u64 *)res_scratch);
    }

    return ret;
}

static u64 w64_child_win_from_pt_common(const u32 *raw, SysFn orig, int is_ex)
{
    u64 packed_pt = (u64)raw[1] | ((u64)raw[2] << 32);
    u64 args[3] = {w64_handle(raw[0]), packed_pt, is_ex ? (u64)raw[3] : 0ull};
    return orig(args);
}

static u64 w64_child_win_from_pt(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    return w64_child_win_from_pt_common(raw, orig, 0);
}

static u64 w64_child_win_from_pt_ex(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    return w64_child_win_from_pt_common(raw, orig, 1);
}

static u64 w64_get_class_info(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;

    u64 dst_va = w64_ptr_strict(raw[2]);
    if (!uok(dst_va, sizeof(WinWndClass32), 1)) {
        return 0;
    }

    u64 scratch_va = w64_scratch(0, sizeof(WinWndClass));
    if (!scratch_va) {
        return 0;
    }

    u64 args[3] = {w64_ptr(raw[0]), w64_ptr(raw[1]), scratch_va};

    u64 ret = orig(args);
    if (ret && uok(dst_va, sizeof(WinWndClass32), 1)) {
        const WinWndClass *src = (const WinWndClass *)scratch_va;
        WinWndClass32 *dst = (WinWndClass32 *)dst_va;
        memset(dst, 0, sizeof *dst);
        dst->style = src->style;
        dst->wnd_proc = (u32)src->wnd_proc;
        dst->cls_extra = src->cls_extra;
        dst->wnd_extra = src->wnd_extra;
        dst->instance = (u32)src->instance;
        dst->icon = (u32)src->icon;
        dst->cursor = (u32)src->cursor;
        dst->background = (u32)src->background;
        dst->menu_name = (u32)src->menu_name;
        dst->class_name = (u32)src->class_name;
    }

    return ret;
}

enum {
    W64_OUT_PTR_REQUIRED = 0u,
    W64_OUT_PTR_ALLOW_NULL = 1u << 0,
    W64_OUT_PTR_WRITE_ALWAYS = 1u << 1,
};

static u64 w64_call_hresult_out_ptr32(SysFn orig, u64 *args, usize out_arg_idx, u32 out32_ptr,
                                      u32 out_flags)
{
    u64 out_va = w64_ptr_strict(out32_ptr);
    int allow_null_out = (out_flags & W64_OUT_PTR_ALLOW_NULL) != 0;
    int write_always = (out_flags & W64_OUT_PTR_WRITE_ALWAYS) != 0;

    if ((!out_va && !allow_null_out) || (out_va && !uok(out_va, sizeof(u32), 1))) {
        return (u64)(u32)E_INVALIDARG;
    }

    u64 scratch_va = 0;

    if (out_va) {
        scratch_va = w64_scratch(0, sizeof(u64));
        if (!scratch_va) {
            return (u64)(u32)E_OUTOFMEMORY;
        }

        *(u64 *)scratch_va = 0;
    }

    args[out_arg_idx] = scratch_va;
    u64 hr = orig(args);

    if (out_va && (write_always || hr == 0) && uok(out_va, sizeof(u32), 1)) {
        *(u32 *)out_va = (u32)(*(const u64 *)scratch_va);
    }

    return hr;
}

static u64 w64_sh_get_special_folder_loc(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    u64 args[3] = {w64_handle(raw[0]), (u64)raw[1], 0};
    return w64_call_hresult_out_ptr32(orig, args, 2, raw[2], W64_OUT_PTR_REQUIRED);
}

static u64 w64_sh_get_known_folder_path(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    u64 args[4] = {w64_ptr_strict(raw[0]), (u64)raw[1], w64_handle(raw[2]), 0};
    return w64_call_hresult_out_ptr32(orig, args, 3, raw[3], W64_OUT_PTR_REQUIRED);
}

static u64 w64_get_error_info(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    u64 args[2] = {(u64)raw[0], 0};
    return w64_call_hresult_out_ptr32(orig, args, 1, raw[1],
                                      W64_OUT_PTR_ALLOW_NULL | W64_OUT_PTR_WRITE_ALWAYS);
}

static u64 w64_sh_get_desktop_folder(const u32 *raw, SysFn orig, const char *name)
{
    (void)orig;
    (void)name;

    u64 out_va = w64_ptr_strict(raw[0]);
    if (out_va && uok(out_va, sizeof(u32), 1)) {
        *(u32 *)out_va = 0;
    }

    return (u64)(u32)E_NOTIMPL;
}

static u64 w64_open_save_file_name(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;

    u64 src_va = w64_ptr_strict(raw[0]);
    if (!uok(src_va, OPENFILENAME32_SIZE_VERSION_400, 1)) {
        return 0;
    }

    u32 size32 = *(const u32 *)src_va;
    if (size32 < OPENFILENAME32_SIZE_VERSION_400) {
        return 0;
    }

    usize copy32 = size32 < sizeof(WinOpenFileName32) ? (usize)size32 : sizeof(WinOpenFileName32);
    if (!uok(src_va, copy32, 1)) {
        return 0;
    }

    WinOpenFileName32 ofn32;
    memset(&ofn32, 0, sizeof ofn32);
    memcpy(&ofn32, (const void *)src_va, copy32);

    if (ofn32.flags & (OFN_ENABLEHOOK | OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE)) {
        return fail(ERROR_CALL_NOT_IMPLEMENTED);
    }

    u64 dst_va = w64_scratch(0, sizeof(WinOpenFileName));
    if (!dst_va) {
        return 0;
    }

    WinOpenFileName *ofn64 = (WinOpenFileName *)dst_va;
    memset(ofn64, 0, sizeof *ofn64);
    ofn64->struct_size = (u32)sizeof(WinOpenFileName);
    ofn64->hwnd_owner = w64_handle(ofn32.hwnd_owner);
    ofn64->instance = w64_ptr(ofn32.instance);
    ofn64->filter = w64_ptr_strict(ofn32.filter);
    ofn64->custom_filter = w64_ptr_strict(ofn32.custom_filter);
    ofn64->max_cust_filter = ofn32.max_cust_filter;
    ofn64->filter_index = ofn32.filter_index;
    ofn64->file = w64_ptr_strict(ofn32.file);
    ofn64->max_file = ofn32.max_file;
    ofn64->file_title = w64_ptr_strict(ofn32.file_title);
    ofn64->max_file_title = ofn32.max_file_title;
    ofn64->initial_dir = w64_ptr_strict(ofn32.initial_dir);
    ofn64->title = w64_ptr_strict(ofn32.title);
    ofn64->flags = ofn32.flags;
    ofn64->def_ext = w64_ptr_strict(ofn32.def_ext);
    ofn64->flags_ex = ofn32.flags_ex;

    u64 args[1] = {dst_va};

    u64 ret = orig(args);
    if (ret && uok(src_va, copy32, 1)) {
        WinOpenFileName32 *out32 = (WinOpenFileName32 *)src_va;
        out32->filter_index = ofn64->filter_index;
        out32->file_offset = ofn64->file_offset;
        out32->file_extension = ofn64->file_extension;
    }

    return ret;
}

static u64 w64_format_message(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    u32 flags = raw[0];

    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
        u64 out_va = w64_ptr_strict(raw[4]);
        if (!out_va || !uok(out_va, sizeof(u32), 1)) {
            return fail(ERROR_NOACCESS);
        }

        u64 scratch_va = w64_scratch(0, sizeof(u64));
        if (!scratch_va) {
            return fail(ERROR_NOACCESS);
        }

        *(u64 *)scratch_va = 0;
        u64 args[7] = {(u64)flags, w64_ptr(raw[1]), (u64)raw[2],    (u64)raw[3],
                       scratch_va, (u64)raw[5],     w64_ptr(raw[6])};

        u64 len = orig(args);
        if (len && uok(out_va, sizeof(u32), 1)) {
            *(u32 *)out_va = (u32)(*(const u64 *)scratch_va);
        }

        return len;
    }

    u64 args[7] = {(u64)flags,  w64_ptr(raw[1]), (u64)raw[2], (u64)raw[3], w64_ptr_strict(raw[4]),
                   (u64)raw[5], w64_ptr(raw[6])};
    return orig(args);
}

static u64 w64_call_wndproc(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u32 msg = r[2];
    u64 wp = (msg == EM_GETSEL) ? w64_ptr_strict(r[3]) : (u64)r[3];
    u64 lp = w64_msg_lparam_is_ptr(msg) ? w64_ptr_strict(r[4]) : (u64)(i64)(i32)r[4];
    u64 a[5] = {w64_wndproc_ptr(r[0]), w64_handle(r[1]), (u64)msg, wp, lp};
    return orig(a);
}

static u64 w64_gqcs(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    /* GetQueuedCompletionStatus(port, lpBytes, lpKey[4B vs 8B], lpOv[4B vs 8B], ms) */
    u64 key32 = w64_ptr_strict(r[2]), ov32 = w64_ptr_strict(r[3]);

    u64 sc = w64_scratch(0, 16);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)(sc + 0) = 0;
    *(u64 *)(sc + 8) = 0;
    u64 a[5] = {w64_handle(r[0]), w64_ptr_strict(r[1]), key32 ? sc : 0, ov32 ? sc + 8 : 0, r[4]};
    u64 ret = orig(a);

    if (key32 && uok(key32, 4, 1)) {
        *(u32 *)key32 = (u32) * (const u64 *)(sc + 0);
    }

    if (ov32 && uok(ov32, 4, 1)) {
        *(u32 *)ov32 = (u32) * (const u64 *)(sc + 8);
    }

    return ret;
}

static u64 w64_open_token_common(const u32 *raw, SysFn orig, int is_thread)
{
    u32 out_idx = is_thread ? 3u : 2u;
    u64 out_va = w64_ptr_strict(raw[out_idx]);

    if (!out_va || !uok(out_va, sizeof(u32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 scratch_va = w64_scratch(0, sizeof(u64));
    if (!scratch_va) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)scratch_va = 0;
    u64 args[4] = {w64_handle(raw[0]), (u64)raw[1], is_thread ? (u64)raw[2] : scratch_va,
                   is_thread ? scratch_va : 0ull};

    u64 ret = orig(args);
    if (ret && uok(out_va, sizeof(u32), 1)) {
        *(u32 *)out_va = (u32)(*(const u64 *)scratch_va);
    }

    return ret;
}

static u64 w64_open_proc_token(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    return w64_open_token_common(raw, orig, 0);
}

static u64 w64_open_thread_token(const u32 *raw, SysFn orig, const char *name)
{
    (void)name;
    return w64_open_token_common(raw, orig, 1);
}

static u64 w64_alloc_sid(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    /* AllocateAndInitializeSid(pAuth, nSubAuth, s0..s7, pSid[4B vs 8B]) */
    u64 out32 = w64_ptr_strict(r[10]);
    if (!out32 || !uok(out32, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 sc = w64_scratch(0, 8);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)sc = 0;
    u64 a[11] = {w64_ptr_strict(r[0]), r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], sc};

    u64 ret = orig(a);
    if (ret && uok(out32, 4, 1)) {
        *(u32 *)out32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

static u64 w64_class_long(const u32 *r, SysFn orig, const char *name)
{
    int is_set = (name[0] == 'S');
    i32 idx = (i32)r[1];
    u64 val = (is_set && idx == GCLP_WNDPROC) ? w64_wndproc_ptr(r[2]) : (u64)r[2];
    u64 a[3] = {w64_handle(r[0]), (u64)(i64)idx, val};
    return orig(a);
}

static u64 w64_u64(const u32 *r, u32 idx) { return (u64)r[idx] | ((u64)r[idx + 1] << 32); }

/* petragpu.dll __cdecl x86 marshalers (every uint64_t arg occupies 2 dwords). */
static u64 w64_gpu_ptr_u64(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[2] = {w64_ptr_strict(r[0]), w64_u64(r, 1)};
    return orig(a);
}

static u64 w64_gpu_u64_1(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[1] = {w64_u64(r, 0)};
    return orig(a);
}

static u64 w64_gpu_u64_2(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[2] = {w64_u64(r, 0), w64_u64(r, 2)};
    return orig(a);
}

static u64 w64_gpu_u64_3(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[3] = {w64_u64(r, 0), w64_u64(r, 2), w64_u64(r, 4)};
    return orig(a);
}

static u64 w64_gpu_u64_5(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[5] = {w64_u64(r, 0), w64_u64(r, 2), w64_u64(r, 4), w64_u64(r, 6), w64_u64(r, 8)};
    return orig(a);
}

static u64 w64_gpu_u64_ptr(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[2] = {w64_u64(r, 0), w64_ptr_strict(r[2])};
    return orig(a);
}

static u64 w64_gpu_alloc_vram_ex(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[5] = {w64_u64(r, 0), w64_u64(r, 2), w64_u64(r, 4), w64_u64(r, 6), w64_ptr_strict(r[8])};
    return orig(a);
}

static u64 w64_gpu_map_vram(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[4] = {w64_u64(r, 0), w64_u64(r, 2), w64_u64(r, 4), w64_ptr_strict(r[6])};
    return orig(a);
}

static u64 w64_gpu_unmap_vram(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 uva = r[3] ? ~0ull : w64_ptr_strict(r[2]);
    u64 a[2] = {w64_u64(r, 0), uva};
    return orig(a);
}

static u64 w64_gpu_vm_map_user(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 uva = r[5] ? ~0ull : w64_ptr_strict(r[4]);
    u64 a[5] = {w64_u64(r, 0), w64_u64(r, 2), uva, w64_u64(r, 6), w64_u64(r, 8)};
    return orig(a);
}

static u64 w64_gpu_submit_cs(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[5] = {w64_u64(r, 0), w64_u64(r, 2), w64_ptr_strict(r[4]), w64_u64(r, 5),
                w64_ptr_strict(r[7])};
    return orig(a);
}

static u64 w64_gpu_query_fault(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[3] = {w64_u64(r, 0), w64_ptr_strict(r[2]), w64_u64(r, 3)};
    return orig(a);
}

/* petranv.dll __cdecl x86 additional marshalers */
static u64 w64_nv_ptr_1(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[1] = {w64_ptr_strict(r[0])};
    return orig(a);
}

static u64 w64_nv_u64_2_ptr(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[3] = {w64_u64(r, 0), w64_u64(r, 2), w64_ptr_strict(r[4])};
    return orig(a);
}

static u64 w64_nv_u64_4(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[4] = {w64_u64(r, 0), w64_u64(r, 2), w64_u64(r, 4), w64_u64(r, 6)};
    return orig(a);
}

static u64 w64_nv_u64_6(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 a[6] = {w64_u64(r, 0), w64_u64(r, 2), w64_u64(r, 4),
                w64_u64(r, 6), w64_u64(r, 8), w64_u64(r, 10)};
    return orig(a);
}

/* CoCreateInstance(rclsid, pUnkOuter, dwClsContext, riid, ppv) -- dispatch WoW64-safe
   COM classes (e.g. XAudio 2.7), and report REGDB_E_CLASSNOTREG for unsupported x64-only ones. */
static u64 w64_co_create_instance(const u32 *r, SysFn orig, const char *name)
{
    (void)orig;
    (void)name;

    u64 ppv32 = w64_ptr_strict(r[4]);
    if (ppv32 && uok(ppv32, 4, 1)) {
        *(u32 *)ppv32 = 0;
    }

    u64 clsid_va = w64_ptr_strict(r[0]);
    if (clsid_va && uok(clsid_va, 16, 0) && ppv32 && uok(ppv32, 4, 1)) {
        u8 clsid[16];
        memcpy(clsid, (const void *)clsid_va, 16);

        u64 hr = 0;
        if (win32_co_create_xaudio2(clsid, ppv32, &hr)) {
            return hr;
        }
    }

    return REGDB_E_CLASSNOTREG;
}

static u64 w64_get_thread_desc(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 out32 = w64_ptr_strict(r[1]);
    if (!out32 || !uok(out32, 4, 1)) {
        return E_INVALIDARG;
    }

    u64 sc = w64_scratch(0, 8);
    if (!sc) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)sc = 0;
    u64 a[2] = {w64_handle(r[0]), sc};

    u64 ret = orig(a);
    if (ret == 0 && uok(out32, 4, 1)) {
        *(u32 *)out32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

/* waveOutOpen(phwo, uDeviceID, pwfx, dwCallback, dwInstance, fdwOpen) */
static u64 w64_wave_out_open(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    u64 phwo32 = w64_ptr_strict(r[0]);
    u32 flags = r[5];
    u64 sc = 0;

    if (!(flags & WAVE_FORMAT_QUERY)) {
        if (!phwo32 || !uok(phwo32, 4, 1)) {
            return MMSYSERR_INVALPARAM;
        }

        sc = w64_scratch(0, 8);
        if (!sc) {
            return MMSYSERR_INVALPARAM;
        }

        *(u64 *)sc = 0;
    }

    u32 cb_type = flags & CALLBACK_TYPEMASK;
    u64 cb_val = (u64)r[3];

    if (cb_type == CALLBACK_FUNCTION) {
        cb_val = w64_ptr_strict(r[3]);
    } else if (cb_type == CALLBACK_EVENT || cb_type == CALLBACK_WINDOW) {
        cb_val = w64_handle(r[3]);
    }

    u64 a[6] = {sc, (u64)r[1], w64_ptr_strict(r[2]), cb_val, (u64)r[4], (u64)flags};

    u64 ret = orig(a);
    if (ret == 0 && sc && phwo32 && uok(phwo32, 4, 1)) {
        *(u32 *)phwo32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

static u64 w64_ver_query_value(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 out32 = w64_ptr_strict(r[2]);
    if (!out32 || !uok(out32, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 sc = w64_scratch(0, 8);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)sc = 0;
    u64 a[4] = {w64_ptr_strict(r[0]), w64_ptr_strict(r[1]), sc, w64_ptr_strict(r[3])};
    u64 ret = orig(a);

    if (uok(out32, 4, 1)) {
        *(u32 *)out32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

static u64 w64_crypt_acquire(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    u64 out32 = w64_ptr_strict(r[0]);
    if (out32 && !uok(out32, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 sc = w64_scratch(0, 8);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)sc = 0;
    u64 a[5] = {out32 ? sc : 0, w64_ptr_strict(r[1]), w64_ptr_strict(r[2]), r[3], r[4]};

    u64 ret = orig(a);
    if (ret && out32 && uok(out32, 4, 1)) {
        *(u32 *)out32 = (u32) * (const u64 *)sc;
    }

    return ret;
}

static u64 w64_send_input(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    /* INPUT32 (28 B: type u32 + 24 B union) -> INPUT64 (40 B: type u32 + pad + 32 B union). */
    u32 cnt = r[0];
    if (!cnt) {
        return 0;
    }

    if (cnt > 16) {
        cnt = 16;
    }

    if (r[2] != 28u) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 src = w64_ptr_strict(r[1]);
    if (!uok(src, 28ull * cnt, 0)) {
        return fail(ERROR_NOACCESS);
    }

    u64 dst = w64_scratch(0, sizeof(WinInput) * cnt);
    if (!dst) {
        return fail(ERROR_NOACCESS);
    }

    memset((void *)dst, 0, sizeof(WinInput) * cnt);
    for (u32 i = 0; i < cnt; i++) {
        const u8 *in = (const u8 *)(src + 28ull * i);
        u8 *out = (u8 *)(dst + sizeof(WinInput) * i);
        u32 type = *(const u32 *)in;
        *(u32 *)out = type;

        if (type == INPUT_MOUSE) { /* dx, dy, mouseData, dwFlags, time, extra */
            memcpy(out + 8, in + 4, 20);
            *(u64 *)(out + 32) = *(const u32 *)(in + 24);
        } else if (type == INPUT_KEYBOARD) { /* wVk, wScan, dwFlags, time, extra */
            memcpy(out + 8, in + 4, 12);
            *(u64 *)(out + 24) = *(const u32 *)(in + 16);
        } else {
            memcpy(out + 8, in + 4, 8);
        }
    }
    u64 a[3] = {cnt, dst, sizeof(WinInput)};
    return orig(a);
}

static u64 w64_cert_verify_time_validity(const u32 *r, SysFn orig, const char *name)
{
    (void)name;

    /* CERT_INFO32 (112 B, NotBefore +32, NotAfter +40) -> CERT_INFO (208 B, NotBefore +64, NotAfter
     * +72). */
    u64 src = w64_ptr_strict(r[1]);
    if (!src || !uok(src, sizeof(WinCertInfo32), 0)) {
        set_err(ERROR_INVALID_PARAMETER);
        return (u64)(i64)-1;
    }

    u64 dst = w64_scratch(0, sizeof(WinCertInfo));
    if (!dst) {
        set_err(ERROR_NOACCESS);
        return (u64)(i64)-1;
    }

    memset((void *)dst, 0, sizeof(WinCertInfo));
    const WinCertInfo32 *c32 = (const WinCertInfo32 *)src;
    WinCertInfo *c64 = (WinCertInfo *)dst;
    c64->not_before = c32->not_before;
    c64->not_after = c32->not_after;
    u64 a[2] = {r[0] ? w64_ptr_strict(r[0]) : 0, dst};
    return orig(a);
}

static u64 w64_lock_file_ex(const u32 *r, SysFn orig, const char *name)
{
    (void)orig;
    (void)name;
    /* Pass the real 32-bit OVERLAPPED address so async ERROR_IO_PENDING
       completions write directly into the caller's WinOverlapped32. */
    return file32_lock_file_ex_w64(w64_handle(r[0]), r[1], r[2], r[3], r[4], w64_ptr_strict(r[5]));
}

static u64 w64_unlock_file_ex(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    /* UnlockFileEx(hFile, dwReserved, nLow, nHigh, lpOverlapped32) */
    u64 dst = 0;

    if (r[4]) {
        u64 src = w64_ptr_strict(r[4]);
        if (!uok(src, sizeof(WinOverlapped32), 0)) {
            return fail(ERROR_NOACCESS);
        }

        dst = w64_scratch(0, sizeof(WinOverlapped));
        if (!dst) {
            return fail(ERROR_NOACCESS);
        }

        const WinOverlapped32 *o32 = (const WinOverlapped32 *)src;
        WinOverlapped *o64 = (WinOverlapped *)dst;
        o64->internal = o32->internal;
        o64->internal_high = o32->internal_high;
        o64->offset = o32->offset;
        o64->offset_high = o32->offset_high;
        o64->event = w64_handle(o32->event);
    }

    u64 a[5] = {w64_handle(r[0]), r[1], r[2], r[3], dst};
    return orig(a);
}

typedef struct WinDataBlob32 {
    u32 cb_data;
    u32 pb_data;
} WinDataBlob32;
WIN_CHECK_SIZE(WinDataBlob32, 8);

typedef struct WinDataBlob64 {
    u32 cb_data;
    u32 pad;
    u64 pb_data;
} WinDataBlob64;
WIN_CHECK_SIZE(WinDataBlob64, 16);

static u64 w64_crypt_dpapi(const u32 *r, SysFn orig, int unprotect)
{
    if (!r[0] || !r[6]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 in32_va = w64_ptr_strict(r[0]);

    u64 out32_va = w64_ptr_strict(r[6]);
    if (!in32_va || !out32_va || !uok(in32_va, sizeof(WinDataBlob32), 0) ||
        !uok(out32_va, sizeof(WinDataBlob32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 ent32_va = 0;

    if (r[2]) {
        ent32_va = w64_ptr_strict(r[2]);
        if (!ent32_va || !uok(ent32_va, sizeof(WinDataBlob32), 0)) {
            return fail(ERROR_NOACCESS);
        }
    }

    u64 pdesc32_va = 0;

    if (unprotect && r[1]) {
        pdesc32_va = w64_ptr_strict(r[1]);
        if (!pdesc32_va || !uok(pdesc32_va, 4, 1)) {
            return fail(ERROR_NOACCESS);
        }
    }

    /* Scratch layout: [0..15] in64, [16..31] ent64, [32..47] out64, [48..55] desc_out64. */
    u64 sc = w64_scratch(0, 64);
    if (!sc) {
        return fail(ERROR_NOACCESS);
    }

    memset((void *)sc, 0, 64);

    WinDataBlob32 in32;
    memcpy(&in32, (const void *)in32_va, sizeof in32);
    WinDataBlob64 *in64 = (WinDataBlob64 *)sc;
    in64->cb_data = in32.cb_data;
    in64->pb_data = in32.pb_data ? w64_ptr_strict(in32.pb_data) : 0;

    u64 ent64_va = 0;

    if (ent32_va) {
        WinDataBlob32 ent32;
        memcpy(&ent32, (const void *)ent32_va, sizeof ent32);
        WinDataBlob64 *ent64 = (WinDataBlob64 *)(sc + 16);
        ent64->cb_data = ent32.cb_data;
        ent64->pb_data = ent32.pb_data ? w64_ptr_strict(ent32.pb_data) : 0;
        ent64_va = sc + 16;
    }

    u64 out64_va = sc + 32;
    u64 desc_arg = unprotect ? (pdesc32_va ? (sc + 48) : 0) : (r[1] ? w64_ptr_strict(r[1]) : 0);
    u64 a[7] = {sc, desc_arg, ent64_va, 0, 0, r[5], out64_va};

    u64 ok = orig(a);
    if (!ok) {
        return 0;
    }

    /* Re-validate caller output pointers after potentially blocking key load. */
    if (!uok(out32_va, sizeof(WinDataBlob32), 1) || (pdesc32_va && !uok(pdesc32_va, 4, 1))) {
        return fail(ERROR_NOACCESS);
    }

    WinDataBlob64 *out64 = (WinDataBlob64 *)out64_va;
    WinDataBlob32 out32;
    out32.cb_data = out64->cb_data;
    out32.pb_data = (u32)out64->pb_data;
    memcpy((void *)out32_va, &out32, sizeof out32);

    if (pdesc32_va) {
        u64 dptr = *(const u64 *)(sc + 48);
        *(u32 *)pdesc32_va = (u32)dptr;
    }

    return 1;
}

static u64 w64_crypt_protect_data(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    return w64_crypt_dpapi(r, orig, 0);
}

static u64 w64_crypt_unprotect_data(const u32 *r, SysFn orig, const char *name)
{
    (void)name;
    return w64_crypt_dpapi(r, orig, 1);
}

static u64 w64_get_overlapped_result(const u32 *r, SysFn orig, const char *name)
{
    (void)orig;
    (void)name;
    /* GetOverlappedResult(hFile, lpOverlapped32, lpNumberOfBytesTransferred, bWait) */
    return win32_get_overlapped_result_w64(w64_handle(r[0]), w64_ptr_strict(r[1]),
                                           r[2] ? w64_ptr_strict(r[2]) : 0, r[3] != 0);
}

/* --------------------------------------------------- Win32 API descriptor table */
/* Bit helpers for concise, readable pointer/handle masks: */
#define P0  (1u << 0)
#define P1  (1u << 1)
#define P2  (1u << 2)
#define P3  (1u << 3)
#define P4  (1u << 4)
#define P5  (1u << 5)
#define P6  (1u << 6)
#define P7  (1u << 7)
#define P8  (1u << 8)
#define P9  (1u << 9)
#define P10 (1u << 10)
#define P11 (1u << 11)
#define P12 (1u << 12)
#define P13 (1u << 13)

static u64 w64_create_icon_indirect(const u32 *registers, SysFn original, const char *name)
{
    (void)name;
    u64 src_va = w64_ptr_strict(registers[0]);

    if (!src_va || !uok(src_va, sizeof(WinIconInfo32), 0)) {
        return fail(ERROR_NOACCESS);
    }

    u64 scratch_va = w64_scratch(0, sizeof(WinIconInfo));

    if (!scratch_va) {
        return fail(ERROR_NOACCESS);
    }

    WinIconInfo32 info32;
    memcpy(&info32, (const void *)src_va, sizeof info32);

    WinIconInfo info64;
    memset(&info64, 0, sizeof info64);
    info64.is_icon = info32.is_icon;
    info64.x_hotspot = info32.x_hotspot;
    info64.y_hotspot = info32.y_hotspot;
    info64.mask_bmp = (u64)info32.mask_bmp;
    info64.color_bmp = (u64)info32.color_bmp;
    memcpy((void *)scratch_va, &info64, sizeof info64);

    u64 args[1] = {scratch_va};
    return original(args);
}

static u64 w64_get_icon_info(const u32 *registers, SysFn original, const char *name)
{
    (void)name;
    u64 dest_va = w64_ptr_strict(registers[1]);

    if (!dest_va || !uok(dest_va, sizeof(WinIconInfo32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 scratch_va = w64_scratch(0, sizeof(WinIconInfo));

    if (!scratch_va) {
        return fail(ERROR_NOACCESS);
    }

    memset((void *)scratch_va, 0, sizeof(WinIconInfo));
    u64 args[2] = {(u64)registers[0], scratch_va};
    u64 result = original(args);

    if (result) {
        WinIconInfo info64;
        memcpy(&info64, (const void *)scratch_va, sizeof info64);

        WinIconInfo32 info32;
        info32.is_icon = info64.is_icon;
        info32.x_hotspot = info64.x_hotspot;
        info32.y_hotspot = info64.y_hotspot;
        info32.mask_bmp = (u32)info64.mask_bmp;
        info32.color_bmp = (u32)info64.color_bmp;
        memcpy((void *)dest_va, &info32, sizeof info32);
    }

    return result;
}

static u64 w64_get_icon_info_ex_common(const u32 *registers, int is_wide)
{
    u64 dest_va = w64_ptr_strict(registers[1]);
    u32 size32 = is_wide ? (u32)sizeof(WinIconInfoExW32) : (u32)sizeof(WinIconInfoExA32);

    if (!dest_va || !uok(dest_va, size32, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 requested_size = 0u;
    memcpy(&requested_size, (const void *)dest_va, sizeof requested_size);

    if (requested_size != size32) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    WinIconInfoExW info64;

    if (!icon_get_info_ex_kernel((u64)registers[0], &info64)) {
        return 0u;
    }

    WinIconInfoExHeader32 header32;
    memset(&header32, 0, sizeof header32);
    header32.cb_size = size32;
    header32.is_icon = info64.is_icon;
    header32.x_hotspot = info64.x_hotspot;
    header32.y_hotspot = info64.y_hotspot;
    header32.mask_bitmap = (u32)info64.mask_bmp;
    header32.color_bitmap = (u32)info64.color_bmp;
    header32.resource_id = info64.res_id;

    if (is_wide) {
        WinIconInfoExW32 info32;
        memset(&info32, 0, sizeof info32);
        info32.header = header32;
        memcpy(info32.module_name, info64.mod_name, sizeof info32.module_name);
        memcpy(info32.resource_name, info64.res_name, sizeof info32.resource_name);
        memcpy((void *)dest_va, &info32, sizeof info32);
    } else {
        WinIconInfoExA32 info32;
        memset(&info32, 0, sizeof info32);
        info32.header = header32;
        win_copy_u16_to_ascii(info64.mod_name, info32.module_name, sizeof info32.module_name);
        win_copy_u16_to_ascii(info64.res_name, info32.resource_name, sizeof info32.resource_name);
        memcpy((void *)dest_va, &info32, sizeof info32);
    }

    return 1u;
}

static u64 w64_get_icon_info_ex_a(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    return w64_get_icon_info_ex_common(registers, 0);
}

static u64 w64_get_icon_info_ex_w(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    return w64_get_icon_info_ex_common(registers, 1);
}

static int w64_menu_item_uses_string_ptr(u32 mask, u32 type)
{
    if (mask & MIIM_STRING) {
        return 1;
    }

    if ((mask & MIIM_TYPE) && !(type & (MFT_SEPARATOR | MFT_BITMAP | MFT_OWNERDRAW))) {
        return 1;
    }

    return 0;
}

static int w64_unpack_menu_item_info(u64 src_va, WinMenuItemInfo *info64_out, u32 *copy32_bytes_out,
                                     u32 *original_cb_size_out)
{
    if (!src_va || !uok(src_va, WIN_MENU_ITEM_INFO32_V4_SIZE, 0)) {
        w32_set_err(ERROR_NOACCESS);
        return 0;
    }

    u32 cb_size = ((const WinMenuItemInfo32 *)src_va)->cb_size;

    if (cb_size < WIN_MENU_ITEM_INFO32_V4_SIZE || !uok(src_va, cb_size, 0)) {
        w32_set_err(ERROR_INVALID_PARAMETER);
        return 0;
    }

    WinMenuItemInfo32 info32;
    memset(&info32, 0, sizeof info32);
    u32 copy_bytes =
        cb_size > (u32)sizeof(WinMenuItemInfo32) ? (u32)sizeof(WinMenuItemInfo32) : cb_size;
    memcpy(&info32, (const void *)src_va, copy_bytes);

    memset(info64_out, 0, sizeof *info64_out);
    info64_out->cb_size = (cb_size >= (u32)sizeof(WinMenuItemInfo32)) ? (u32)sizeof(WinMenuItemInfo)
                                                                      : WIN_MENU_ITEM_INFO_V4_SIZE;
    info64_out->mask = info32.mask;
    info64_out->type = info32.type;
    info64_out->state = info32.state;
    info64_out->id = info32.id;
    info64_out->submenu = (u64)info32.submenu;
    info64_out->hbmp_checked = (u64)info32.hbmp_checked;
    info64_out->hbmp_unchecked = (u64)info32.hbmp_unchecked;
    info64_out->item_data = (u64)info32.item_data;
    info64_out->type_data = w64_menu_item_uses_string_ptr(info32.mask, info32.type)
                                ? w64_ptr_strict(info32.type_data)
                                : (u64)info32.type_data;
    info64_out->cch = info32.cch;
    info64_out->hbmp_item = (u64)info32.hbmp_item;

    if (copy32_bytes_out) {
        *copy32_bytes_out = copy_bytes;
    }

    if (original_cb_size_out) {
        *original_cb_size_out = cb_size;
    }

    return 1;
}

static u64 w64_get_menu_item_info_common(const u32 *registers, int is_wide)
{
    u64 user_va = w64_ptr_strict(registers[3]);
    WinMenuItemInfo info64;
    u32 copy_bytes = 0u;
    u32 original_cb_size = 0u;

    if (!w64_unpack_menu_item_info(user_va, &info64, &copy_bytes, &original_cb_size)) {
        return 0u;
    }

    if (!uok(user_va, copy_bytes, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!menu_get_item_info_kernel((u64)registers[0], registers[1], registers[2] != 0u, is_wide,
                                   &info64)) {
        return 0u;
    }

    WinMenuItemInfo32 info32;
    memset(&info32, 0, sizeof info32);
    info32.cb_size = original_cb_size;
    info32.mask = info64.mask;
    info32.type = info64.type;
    info32.state = info64.state;
    info32.id = info64.id;
    info32.submenu = (u32)info64.submenu;
    info32.hbmp_checked = (u32)info64.hbmp_checked;
    info32.hbmp_unchecked = (u32)info64.hbmp_unchecked;
    info32.item_data = (u32)info64.item_data;
    info32.type_data = (u32)info64.type_data;
    info32.cch = info64.cch;
    info32.hbmp_item = (u32)info64.hbmp_item;
    memcpy((void *)user_va, &info32, copy_bytes);
    return 1u;
}

static u64 w64_get_menu_item_info_a(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    return w64_get_menu_item_info_common(registers, 0);
}

static u64 w64_get_menu_item_info_w(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    return w64_get_menu_item_info_common(registers, 1);
}

static u64 w64_set_menu_item_info_common(const u32 *registers, int is_wide)
{
    WinMenuItemInfo info64;

    if (!w64_unpack_menu_item_info(w64_ptr_strict(registers[3]), &info64, NULL, NULL)) {
        return 0u;
    }

    return menu_set_item_info_kernel((u64)registers[0], registers[1], registers[2] != 0u, is_wide,
                                     &info64);
}

static u64 w64_set_menu_item_info_a(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    return w64_set_menu_item_info_common(registers, 0);
}

static u64 w64_set_menu_item_info_w(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    return w64_set_menu_item_info_common(registers, 1);
}

static u64 w64_insert_menu_item_common(const u32 *registers, int is_wide)
{
    WinMenuItemInfo info64;

    if (!w64_unpack_menu_item_info(w64_ptr_strict(registers[3]), &info64, NULL, NULL)) {
        return 0u;
    }

    return menu_insert_item_kernel((u64)registers[0], registers[1], registers[2] != 0u, is_wide,
                                   &info64);
}

static u64 w64_insert_menu_item_a(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    return w64_insert_menu_item_common(registers, 0);
}

static u64 w64_insert_menu_item_w(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    return w64_insert_menu_item_common(registers, 1);
}

static u64 w64_append_menu(const u32 *registers, SysFn original, const char *name)
{
    (void)name;
    u32 flags = registers[1];
    u64 new_item = (flags & (MF_SEPARATOR | MF_BITMAP | MF_OWNERDRAW))
                       ? (u64)registers[3]
                       : w64_ptr_strict(registers[3]);
    u64 args[4] = {(u64)registers[0], (u64)flags, (u64)registers[2], new_item};
    return original(args);
}

static u64 w64_insert_or_modify_menu(const u32 *registers, SysFn original, const char *name)
{
    (void)name;
    u32 flags = registers[2];
    u64 new_item = (flags & (MF_SEPARATOR | MF_BITMAP | MF_OWNERDRAW))
                       ? (u64)registers[4]
                       : w64_ptr_strict(registers[4]);
    u64 args[5] = {(u64)registers[0], (u64)registers[1], (u64)flags, (u64)registers[3], new_item};
    return original(args);
}

static u64 w64_get_menu_info(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    u64 user_va = w64_ptr_strict(registers[1]);

    if (!user_va || !uok(user_va, sizeof(WinMenuInfo32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    WinMenuInfo32 info32;
    memcpy(&info32, (const void *)user_va, sizeof info32);

    if (info32.cb_size < (u32)sizeof(WinMenuInfo32)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    WinMenuInfo info64;
    memset(&info64, 0, sizeof info64);
    info64.cb_size = (u32)sizeof(WinMenuInfo);
    info64.mask = info32.mask;

    if (!menu_get_info_kernel((u64)registers[0], &info64)) {
        return 0u;
    }

    info32.style = info64.style;
    info32.cy_max = info64.cy_max;
    info32.hbr_back = (u32)info64.hbr_back;
    info32.context_help_id = info64.context_help_id;
    info32.menu_data = (u32)info64.menu_data;
    memcpy((void *)user_va, &info32, sizeof info32);
    return 1u;
}

static u64 w64_set_menu_info(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    u64 user_va = w64_ptr_strict(registers[1]);

    if (!user_va || !uok(user_va, sizeof(WinMenuInfo32), 0)) {
        return fail(ERROR_NOACCESS);
    }

    WinMenuInfo32 info32;
    memcpy(&info32, (const void *)user_va, sizeof info32);

    if (info32.cb_size < (u32)sizeof(WinMenuInfo32)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    WinMenuInfo info64;
    memset(&info64, 0, sizeof info64);
    info64.cb_size = (u32)sizeof(WinMenuInfo);
    info64.mask = info32.mask;
    info64.style = info32.style;
    info64.cy_max = info32.cy_max;
    info64.hbr_back = (u64)info32.hbr_back;
    info64.context_help_id = info32.context_help_id;
    info64.menu_data = (u64)info32.menu_data;
    return menu_set_info_kernel((u64)registers[0], &info64);
}

static u64 w64_get_menu_bar_info(const u32 *registers, SysFn original, const char *name)
{
    (void)original;
    (void)name;
    u64 user_va = w64_ptr_strict(registers[3]);

    if (!user_va || !uok(user_va, sizeof(WinMenuBarInfo32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    WinMenuBarInfo32 info32;
    memcpy(&info32, (const void *)user_va, sizeof info32);

    if (info32.cb_size < (u32)sizeof(WinMenuBarInfo32)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    WinMenuBarInfo info64;
    memset(&info64, 0, sizeof info64);
    info64.cb_size = (u32)sizeof(WinMenuBarInfo);

    if (!menu_get_bar_info_kernel(w64_handle(registers[0]), registers[1], registers[2], &info64)) {
        return 0u;
    }

    info32.left = info64.left;
    info32.top = info64.top;
    info32.right = info64.right;
    info32.bottom = info64.bottom;
    info32.hmenu = (u32)info64.hmenu;
    info32.hwnd_menu = (u32)info64.hwnd_menu;
    info32.flags = info64.flags;
    memcpy((void *)user_va, &info32, sizeof info32);
    return 1u;
}

static u64 w64_track_mouse_event(const u32 *registers, SysFn original, const char *name)
{
    (void)name;
    u64 user_va = w64_ptr_strict(registers[0]);

    if (!user_va || !uok(user_va, sizeof(WinTrackMouseEvent32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    WinTrackMouseEvent32 tme32;
    memcpy(&tme32, (const void *)user_va, sizeof tme32);

    if (tme32.cb_size != sizeof(WinTrackMouseEvent32)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 scratch_va = w64_scratch(0, sizeof(WinTrackMouseEvent));

    if (!scratch_va) {
        return fail(ERROR_NOACCESS);
    }

    WinTrackMouseEvent tme64;
    memset(&tme64, 0, sizeof tme64);
    tme64.cb_size = (u32)sizeof(WinTrackMouseEvent);
    tme64.flags = tme32.flags;
    tme64.hwnd_track = w64_handle(tme32.hwnd_track);
    tme64.hover_time = tme32.hover_time;
    memcpy((void *)scratch_va, &tme64, sizeof tme64);

    u64 args[1] = {scratch_va};
    u64 result = original(args);

    if (result && (tme32.flags & TME_QUERY)) {
        memcpy(&tme64, (const void *)scratch_va, sizeof tme64);
        tme32.flags = tme64.flags;
        tme32.hwnd_track = (u32)tme64.hwnd_track;
        tme32.hover_time = tme64.hover_time;
        memcpy((void *)user_va, &tme32, sizeof tme32);
    }

    return result;
}

static const W64Desc k_w64_descs[] = {
    /* Process / startup / env / system */
    {"ExitProcess", 1, 0, 0, 0, NULL},
    {"TerminateProcess", 2, 0, 0, P0, NULL},
    {"OpenProcess", 3, 0, 0, 0, NULL},
    {"GetExitCodeProcess", 2, 0, P1, P0, NULL},
    {"GetProcessId", 1, 0, 0, P0, NULL},
    {"DebugBreak", 0, 0, 0, 0, NULL},
    {"IsDebuggerPresent", 0, 0, 0, 0, NULL},
    {"CheckRemoteDebuggerPresent", 2, 0, P1, P0, NULL},
    {"GetCommandLineA", 0, 0, 0, 0, NULL},
    {"GetCommandLineW", 0, 0, 0, 0, NULL},
    {"GetStartupInfoA", 1, 0, P0, 0, w64_get_startup_info},
    {"GetStartupInfoW", 1, 0, P0, 0, w64_get_startup_info},
    {"CreateProcessA", 10, 0, 0, 0, w64_create_process},
    {"CreateProcessW", 10, 0, 0, 0, w64_create_process},
    {"EncodePointer", 1, 0, 0, 0, NULL},
    {"DecodePointer", 1, 0, 0, 0, NULL},
    {"GetEnvironmentVariableA", 3, 0, P0 | P1, 0, NULL},
    {"GetEnvironmentVariableW", 3, 0, P0 | P1, 0, NULL},
    {"SetEnvironmentVariableA", 2, 0, P0 | P1, 0, NULL},
    {"SetEnvironmentVariableW", 2, 0, P0 | P1, 0, NULL},
    {"GetEnvironmentStrings", 0, 0, 0, 0, NULL},
    {"GetEnvironmentStringsA", 0, 0, 0, 0, NULL},
    {"GetEnvironmentStringsW", 0, 0, 0, 0, NULL},
    {"FreeEnvironmentStringsA", 1, 0, P0, 0, NULL},
    {"FreeEnvironmentStringsW", 1, 0, P0, 0, NULL},
    {"ExpandEnvironmentStringsA", 3, 0, P0 | P1, 0, NULL},
    {"ExpandEnvironmentStringsW", 3, 0, P0 | P1, 0, NULL},
    {"OutputDebugStringA", 1, 0, P0, 0, NULL},
    {"OutputDebugStringW", 1, 0, P0, 0, NULL},
    {"GetProcessAffinityMask", 3, 0, 0, 0, w64_get_proc_affinity},
    {"IsProcessorFeaturePresent", 1, 0, 0, 0, NULL},
    {"GetEnabledXStateFeatures", 0, 1, 0, 0, NULL},
    {"GetCurrentProcessorNumber", 0, 0, 0, 0, NULL},
    {"GetSystemInfo", 1, 0, P0, 0, w64_get_system_info},
    {"GetNativeSystemInfo", 1, 0, P0, 0, w64_get_system_info},
    {"GetSystemDirectoryA", 2, 0, P0, 0, NULL},
    {"GetSystemDirectoryW", 2, 0, P0, 0, NULL},
    {"GetSystemWow64DirectoryA", 2, 0, P0, 0, NULL},
    {"GetSystemWow64DirectoryW", 2, 0, P0, 0, NULL},
    {"GetWindowsDirectoryA", 2, 0, P0, 0, NULL},
    {"GetWindowsDirectoryW", 2, 0, P0, 0, NULL},
    {"GetSystemWindowsDirectoryA", 2, 0, P0, 0, NULL},
    {"GetSystemWindowsDirectoryW", 2, 0, P0, 0, NULL},
    {"IsWow64Process", 2, 0, P1, P0, NULL},
    {"GetVersion", 0, 0, 0, 0, NULL},
    {"GetVersionExA", 1, 0, P0, 0, NULL},
    {"GetVersionExW", 1, 0, P0, 0, NULL},
    {"SetErrorMode", 1, 0, 0, 0, NULL},
    {"GetErrorMode", 0, 0, 0, 0, NULL},
    {"SetThreadErrorMode", 2, 0, P1, 0, NULL},
    {"SetUnhandledExceptionFilter", 1, 0, P0, 0, NULL},
    {"UnhandledExceptionFilter", 1, 0, P0, 0, NULL},
    {"RaiseFailFastException", 3, 0, P0 | P1, 0, NULL},
    {"FlushInstructionCache", 3, 0, P1, P0, NULL},
    {"FlushProcessWriteBuffers", 0, 0, 0, 0, NULL},
    {"CreateToolhelp32Snapshot", 2, 0, 0, 0, NULL},
    {"Process32First", 2, 0, 0, 0, w64_proc32_entry},
    {"Process32Next", 2, 0, 0, 0, w64_proc32_entry},
    {"Process32FirstW", 2, 0, 0, 0, w64_proc32_entry},
    {"Process32NextW", 2, 0, 0, 0, w64_proc32_entry},
    {"Module32First", 2, 0, 0, 0, w64_mod32_entry},
    {"Module32Next", 2, 0, 0, 0, w64_mod32_entry},
    {"Module32FirstW", 2, 0, 0, 0, w64_mod32_entry},
    {"Module32NextW", 2, 0, 0, 0, w64_mod32_entry},
    {"GetComputerNameA", 2, 0, P0 | P1, 0, NULL},
    {"GetComputerNameW", 2, 0, P0 | P1, 0, NULL},
    {"GetComputerNameExA", 3, 0, P1 | P2, 0, NULL},
    {"GetComputerNameExW", 3, 0, P1 | P2, 0, NULL},
    {"GetUserNameA", 2, 0, P0 | P1, 0, NULL},
    {"GetUserNameW", 2, 0, P0 | P1, 0, NULL},
    {"GetActiveProcessorCount", 1, 0, 0, 0, NULL},
    {"GetActiveProcessorGroupCount", 0, 0, 0, 0, NULL},
    {"GetMaximumProcessorCount", 1, 0, 0, 0, NULL},
    {"GetMaximumProcessorGroupCount", 0, 0, 0, 0, NULL},
    {"QueryFullProcessImageNameA", 4, 0, P2 | P3, P0, NULL},
    {"QueryFullProcessImageNameW", 4, 0, P2 | P3, P0, NULL},
    {"GetProcessTimes", 5, 0, P1 | P2 | P3 | P4, P0, NULL},
    {"GetThreadTimes", 5, 0, P1 | P2 | P3 | P4, P0, NULL},
    {"ProcessIdToSessionId", 2, 0, P1, 0, NULL},
    {"WTSGetActiveConsoleSessionId", 0, 0, 0, 0, NULL},

    /* Modules & resources */
    {"GetModuleHandleA", 1, 0, P0, 0, NULL},
    {"GetModuleHandleW", 1, 0, P0, 0, NULL},
    {"GetModuleHandleExA", 3, 0, 0, 0, w64_get_mod_handle_ex},
    {"GetModuleHandleExW", 3, 0, 0, 0, w64_get_mod_handle_ex},
    {"GetModuleFileNameA", 3, 0, P0 | P1, 0, NULL},
    {"GetModuleFileNameW", 3, 0, P0 | P1, 0, NULL},
    {"LoadLibraryA", 1, 0, P0, 0, NULL},
    {"LoadLibraryW", 1, 0, P0, 0, NULL},
    {"LoadLibraryExA", 3, 0, P0, 0, NULL},
    {"LoadLibraryExW", 3, 0, P0, 0, NULL},
    {"FreeLibrary", 1, 0, P0, 0, NULL},
    {"FreeLibraryAndExitThread", 2, 0, P0, 0, NULL},
    {"GetProcAddress", 2, 0, P0 | P1, 0, NULL},
    {"DisableThreadLibraryCalls", 1, 0, P0, 0, NULL},
    {"SetDefaultDllDirectories", 1, 0, 0, 0, NULL},
    {"FindResourceA", 3, 0, P0 | P1 | P2, 0, NULL},
    {"FindResourceW", 3, 0, P0 | P1 | P2, 0, NULL},
    {"FindResourceExA", 4, 0, P0 | P1 | P2, 0, NULL},
    {"FindResourceExW", 4, 0, P0 | P1 | P2, 0, NULL},
    {"LoadResource", 2, 0, P0 | P1, 0, NULL},
    {"LockResource", 1, 0, P0, 0, NULL},
    {"SizeofResource", 2, 0, P0 | P1, 0, NULL},
    {"FreeResource", 1, 0, P0, 0, NULL},

    /* Memory & Heap */
    {"VirtualAlloc", 4, 0, P0, 0, NULL},
    {"VirtualFree", 3, 0, P0, 0, NULL},
    {"VirtualProtect", 4, 0, P0 | P3, 0, NULL},
    {"VirtualQuery", 3, 0, 0, 0, w64_virtual_query},
    {"VirtualAllocEx", 5, 0, P1, P0, NULL},
    {"VirtualFreeEx", 4, 0, P1, P0, NULL},
    {"VirtualProtectEx", 5, 0, P1 | P4, P0, NULL},
    {"VirtualQueryEx", 4, 0, 0, 0, w64_virtual_query},
    {"VirtualLock", 2, 0, P0, 0, NULL},
    {"VirtualUnlock", 2, 0, P0, 0, NULL},
    {"GlobalMemoryStatusEx", 1, 0, P0, 0, NULL},
    {"GlobalMemoryStatus", 1, 0, 0, 0, w64_global_memory_status},
    {"GetLargePageMinimum", 0, 0, 0, 0, NULL},
    {"HeapCreate", 3, 0, 0, 0, NULL},
    {"HeapDestroy", 1, 0, P0, 0, NULL},
    {"HeapValidate", 3, 0, P0 | P2, 0, NULL},
    {"HeapCompact", 2, 0, P0, 0, NULL},
    {"HeapSetInformation", 4, 0, P0 | P2, 0, NULL},
    {"HeapQueryInformation", 5, 0, P0 | P2 | P4, 0, NULL},
    {"GetProcessHeaps", 2, 0, 0, 0, w64_get_process_heaps},
    {"_PetraKernelHeapAlloc", 3, 0, P0, 0, NULL},
    {"_PetraKernelHeapFree", 3, 0, P0 | P2, 0, NULL},
    {"_PetraKernelHeapReAlloc", 4, 0, P0 | P2, 0, NULL},
    {"_PetraKernelHeapSize", 3, 0, P0 | P2, 0, NULL},
    {"_PetraKernelWaitOnAddress", 4, 0, P0 | P1, 0, NULL},
    {"_PetraKernelWakeByAddressSingle", 1, 0, P0, 0, NULL},
    {"_PetraKernelWakeByAddressAll", 1, 0, P0, 0, NULL},
    {"WaitOnAddress", 4, 0, P0 | P1, 0, NULL},
    {"WakeByAddressSingle", 1, 0, P0, 0, NULL},
    {"WakeByAddressAll", 1, 0, P0, 0, NULL},
    {"CoTaskMemAlloc", 1, 0, 0, 0, NULL},
    {"CoTaskMemFree", 1, 0, P0, 0, NULL},

    /* Console & standard handles */
    {"GetStdHandle", 1, 0, 0, 0, NULL},
    {"SetStdHandle", 2, 0, 0, P1, NULL},
    {"WriteFile", 5, 0, 0, 0, w64_rw_file},
    {"ReadFile", 5, 0, 0, 0, w64_rw_file},
    {"WriteConsoleA", 5, 0, P1 | P3 | P4, P0, NULL},
    {"WriteConsoleW", 5, 0, P1 | P3 | P4, P0, NULL},
    {"ReadConsoleA", 5, 0, P1 | P3 | P4, P0, NULL},
    {"ReadConsoleW", 5, 0, P1 | P3 | P4, P0, NULL},
    {"GetNumberOfConsoleInputEvents", 2, 0, P1, P0, NULL},
    {"ReadConsoleInputA", 4, 0, P1 | P3, P0, NULL},
    {"ReadConsoleInputW", 4, 0, P1 | P3, P0, NULL},
    {"PeekConsoleInputA", 4, 0, P1 | P3, P0, NULL},
    {"PeekConsoleInputW", 4, 0, P1 | P3, P0, NULL},
    {"GetConsoleMode", 2, 0, P1, P0, NULL},
    {"SetConsoleMode", 2, 0, 0, P0, NULL},
    {"GetConsoleCP", 0, 0, 0, 0, NULL},
    {"GetConsoleOutputCP", 0, 0, 0, 0, NULL},
    {"SetConsoleCP", 1, 0, 0, 0, NULL},
    {"SetConsoleOutputCP", 1, 0, 0, 0, NULL},
    {"SetConsoleTitleA", 1, 0, P0, 0, NULL},
    {"SetConsoleTitleW", 1, 0, P0, 0, NULL},
    {"SetConsoleCtrlHandler", 2, 0, P0, 0, NULL},
    {"GenerateConsoleCtrlEvent", 2, 0, 0, 0, NULL},
    {"SetConsoleTextAttribute", 2, 0, 0, P0, NULL},
    {"GetConsoleScreenBufferInfo", 2, 0, P1, P0, NULL},
    {"SetConsoleCursorPosition", 2, 0, 0, P0, NULL},
    {"GetConsoleWindow", 0, 0, 0, 0, NULL},
    {"AllocConsole", 0, 0, 0, 0, NULL},
    {"FreeConsole", 0, 0, 0, 0, NULL},
    {"AttachConsole", 1, 0, 0, 0, NULL},
    {"GetFileType", 1, 0, 0, P0, NULL},
    {"FlushFileBuffers", 1, 0, 0, P0, NULL},
    {"CloseHandle", 1, 0, 0, P0, NULL},
    {"DuplicateHandle", 7, 0, 0, 0, w64_duplicate_handle},
    {"SetHandleInformation", 3, 0, 0, P0, NULL},
    {"GetHandleInformation", 2, 0, P1, P0, NULL},
    {"SetHandleCount", 1, 0, 0, 0, NULL},
    {"CompareObjectHandles", 2, 0, 0, P0 | P1, NULL},

    /* File system & mappings & pipes (file32) */
    {"CreateFileA", 7, 0, 0, 0, w64_create_file},
    {"CreateFileW", 7, 0, 0, 0, w64_create_file},
    {"SetFilePointer", 4, 0, P2, P0, NULL},
    {"SetFilePointerEx", 5, 0, 0, 0, w64_set_file_pointer_ex},
    {"GetFileSize", 2, 0, P1, P0, NULL},
    {"GetFileSizeEx", 2, 0, P1, P0, NULL},
    {"SetEndOfFile", 1, 0, 0, P0, NULL},
    {"GetFileAttributesA", 1, 0, P0, 0, NULL},
    {"GetFileAttributesW", 1, 0, P0, 0, NULL},
    {"GetFileAttributesExA", 3, 0, P0 | P2, 0, NULL},
    {"GetFileAttributesExW", 3, 0, P0 | P2, 0, NULL},
    {"SetFileAttributesA", 2, 0, P0, 0, NULL},
    {"SetFileAttributesW", 2, 0, P0, 0, NULL},
    {"GetFileInformationByHandle", 2, 0, P1, P0, NULL},
    {"GetFileInformationByHandleEx", 4, 0, P2, P0, NULL},
    {"SetFileInformationByHandle", 4, 0, P2, P0, NULL},
    {"GetFinalPathNameByHandleA", 4, 0, P1, P0, NULL},
    {"GetFinalPathNameByHandleW", 4, 0, P1, P0, NULL},
    {"DeleteFileA", 1, 0, P0, 0, NULL},
    {"DeleteFileW", 1, 0, P0, 0, NULL},
    {"MoveFileA", 2, 0, P0 | P1, 0, NULL},
    {"MoveFileW", 2, 0, P0 | P1, 0, NULL},
    {"MoveFileExA", 3, 0, P0 | P1, 0, NULL},
    {"MoveFileExW", 3, 0, P0 | P1, 0, NULL},
    {"MoveFileWithProgressA", 5, 0, P0 | P1 | P2 | P3, 0, NULL},
    {"MoveFileWithProgressW", 5, 0, P0 | P1 | P2 | P3, 0, NULL},
    {"CopyFileExW", 6, 0, P0 | P1 | P2 | P3 | P4, 0, NULL},
    {"SetFileApisToOEM", 0, 0, 0, 0, NULL},
    {"SetFileApisToANSI", 0, 0, 0, 0, NULL},
    {"SetPriorityClass", 2, 0, 0, P0, NULL},
    {"GetCompressedFileSizeW", 2, 0, P0 | P1, 0, NULL},
    {"GetVolumeInformationW", 8, 0, P0 | P1 | P3 | P4 | P5 | P6, 0, NULL},
    {"FileTimeToDosDateTime", 3, 0, P0 | P1 | P2, 0, NULL},
    {"DosDateTimeToFileTime", 3, 0, P2, 0, NULL},
    {"CopyFileA", 3, 0, P0 | P1, 0, NULL},
    {"CopyFileW", 3, 0, P0 | P1, 0, NULL},
    {"CreateDirectoryA", 2, 0, 0, 0, w64_create_dir},
    {"CreateDirectoryW", 2, 0, 0, 0, w64_create_dir},
    {"RemoveDirectoryA", 1, 0, P0, 0, NULL},
    {"RemoveDirectoryW", 1, 0, P0, 0, NULL},
    {"FindFirstFileA", 2, 0, P0 | P1, 0, NULL},
    {"FindFirstFileW", 2, 0, P0 | P1, 0, NULL},
    {"FindFirstFileExA", 6, 0, P0 | P2 | P4, 0, NULL},
    {"FindFirstFileExW", 6, 0, P0 | P2 | P4, 0, NULL},
    {"FindNextFileA", 2, 0, P1, P0, NULL},
    {"FindNextFileW", 2, 0, P1, P0, NULL},
    {"FindClose", 1, 0, 0, P0, NULL},
    {"GetCurrentDirectoryA", 2, 0, P1, 0, NULL},
    {"GetCurrentDirectoryW", 2, 0, P1, 0, NULL},
    {"SetCurrentDirectoryA", 1, 0, P0, 0, NULL},
    {"SetCurrentDirectoryW", 1, 0, P0, 0, NULL},
    {"GetFullPathNameA", 4, 0, 0, 0, w64_get_full_path_name},
    {"GetFullPathNameW", 4, 0, 0, 0, w64_get_full_path_name},
    {"GetTempPathA", 2, 0, P1, 0, NULL},
    {"GetTempPathW", 2, 0, P1, 0, NULL},
    {"GetTempPath2A", 2, 0, P1, 0, NULL},
    {"GetTempPath2W", 2, 0, P1, 0, NULL},
    {"GetTempFileNameA", 4, 0, P0 | P1 | P3, 0, NULL},
    {"GetTempFileNameW", 4, 0, P0 | P1 | P3, 0, NULL},
    {"GetDriveTypeA", 1, 0, P0, 0, NULL},
    {"GetDriveTypeW", 1, 0, P0, 0, NULL},
    {"GetLogicalDrives", 0, 0, 0, 0, NULL},
    {"GetLogicalDriveStringsA", 2, 0, P1, 0, NULL},
    {"GetLogicalDriveStringsW", 2, 0, P1, 0, NULL},
    {"GetDiskFreeSpaceExA", 4, 0, P0 | P1 | P2 | P3, 0, NULL},
    {"GetDiskFreeSpaceExW", 4, 0, P0 | P1 | P2 | P3, 0, NULL},
    {"GetFileTime", 4, 0, P1 | P2 | P3, P0, NULL},
    {"SetFileTime", 4, 0, P1 | P2 | P3, P0, NULL},
    {"CreateFileMappingA", 6, 0, 0, 0, w64_create_file_mapping},
    {"CreateFileMappingW", 6, 0, 0, 0, w64_create_file_mapping},
    {"OpenFileMappingA", 3, 0, P2, 0, NULL},
    {"OpenFileMappingW", 3, 0, P2, 0, NULL},
    {"MapViewOfFile", 5, 0, 0, P0, NULL},
    {"MapViewOfFileEx", 6, 0, P5, P0, NULL},
    {"UnmapViewOfFile", 1, 0, P0, 0, NULL},
    {"FlushViewOfFile", 2, 0, P0, 0, NULL},
    {"CreatePipe", 4, 0, 0, 0, w64_create_pipe},
    {"PeekNamedPipe", 6, 0, P1 | P3 | P4 | P5, P0, NULL},
    {"GetShortPathNameA", 3, 0, P0 | P1, 0, NULL},
    {"GetShortPathNameW", 3, 0, P0 | P1, 0, NULL},
    {"GetLongPathNameW", 3, 0, P0 | P1, 0, NULL},
    {"LockFile", 5, 0, 0, P0, NULL},
    {"LockFileEx", 6, 0, 0, 0, w64_lock_file_ex},
    {"UnlockFile", 5, 0, 0, P0, NULL},
    {"UnlockFileEx", 5, 0, 0, 0, w64_unlock_file_ex},
    {"SearchPathA", 6, 0, 0, 0, w64_search_path},
    {"SearchPathW", 6, 0, 0, 0, w64_search_path},
    {"SetDllDirectoryA", 1, 0, P0, 0, NULL},
    {"SetDllDirectoryW", 1, 0, P0, 0, NULL},
    {"AddDllDirectory", 1, 0, P0, 0, NULL},
    {"RemoveDllDirectory", 1, 0, 0, 0, NULL},

    /* Threads, synchronization, TLS, FLS (sync32) */
    {"CreateThread", 6, 0, 0, 0, w64_create_thread},
    {"ExitThread", 1, 0, 0, 0, NULL},
    {"TerminateThread", 2, 0, 0, P0, NULL},
    {"GetExitCodeThread", 2, 0, 0, 0, w64_get_exit_code_thread},
    {"ResumeThread", 1, 0, 0, P0, NULL},
    {"SuspendThread", 1, 0, 0, P0, NULL},
    {"QueueUserAPC", 3, 0, P0, P1, NULL},
    {"SwitchToThread", 0, 0, 0, 0, NULL},
    {"GetThreadId", 1, 0, 0, P0, NULL},
    {"OpenThread", 3, 0, 0, 0, NULL},
    {"SetThreadPriority", 2, 0, 0, P0, NULL},
    {"GetThreadPriority", 1, 0, 0, P0, NULL},
    {"SetThreadAffinityMask", 2, 0, 0, P0, NULL},
    {"WaitForSingleObject", 2, 0, 0, P0, NULL},
    {"WaitForSingleObjectEx", 3, 0, 0, P0, NULL},
    {"WaitForMultipleObjects", 4, 0, 0, 0, w64_wait_multiple},
    {"WaitForMultipleObjectsEx", 5, 0, 0, 0, w64_wait_multiple},
    {"SignalObjectAndWait", 4, 0, 0, P0 | P1, NULL},
    {"Sleep", 1, 0, 0, 0, NULL},
    {"SleepEx", 2, 0, 0, 0, NULL},
    {"CreateEventA", 4, 0, 0, 0, w64_create_sync_sa},
    {"CreateEventW", 4, 0, 0, 0, w64_create_sync_sa},
    {"CreateEventExA", 4, 0, 0, 0, w64_create_sync_sa},
    {"CreateEventExW", 4, 0, 0, 0, w64_create_sync_sa},
    {"OpenEventA", 3, 0, P2, 0, NULL},
    {"OpenEventW", 3, 0, P2, 0, NULL},
    {"SetEvent", 1, 0, 0, P0, NULL},
    {"ResetEvent", 1, 0, 0, P0, NULL},
    {"CreateSemaphoreA", 4, 0, 0, 0, w64_create_sync_sa},
    {"CreateSemaphoreW", 4, 0, 0, 0, w64_create_sync_sa},
    {"CreateSemaphoreExA", 6, 0, 0, 0, w64_create_sync_sa},
    {"CreateSemaphoreExW", 6, 0, 0, 0, w64_create_sync_sa},
    {"OpenSemaphoreA", 3, 0, P2, 0, NULL},
    {"OpenSemaphoreW", 3, 0, P2, 0, NULL},
    {"ReleaseSemaphore", 3, 0, P2, P0, NULL},
    {"CreateMutexA", 3, 0, 0, 0, w64_create_sync_sa},
    {"CreateMutexW", 3, 0, 0, 0, w64_create_sync_sa},
    {"CreateMutexExA", 4, 0, 0, 0, w64_create_sync_sa},
    {"CreateMutexExW", 4, 0, 0, 0, w64_create_sync_sa},
    {"OpenMutexA", 3, 0, P2, 0, NULL},
    {"OpenMutexW", 3, 0, P2, 0, NULL},
    {"ReleaseMutex", 1, 0, 0, P0, NULL},
    {"CreateWaitableTimerA", 3, 0, 0, 0, w64_create_sync_sa},
    {"CreateWaitableTimerW", 3, 0, 0, 0, w64_create_sync_sa},
    {"CreateWaitableTimerExW", 4, 0, 0, 0, w64_create_sync_sa},
    {"SetWaitableTimer", 6, 0, P1 | P3, P0, NULL},
    {"CancelWaitableTimer", 1, 0, 0, P0, NULL},
    {"TlsAlloc", 0, 0, 0, 0, NULL},
    {"TlsFree", 1, 0, 0, 0, NULL},
    {"FlsAlloc", 1, 0, P0, 0, NULL},
    {"FlsFree", 1, 0, 0, 0, NULL},

    /* Time & NLS & strings */
    {"GetTickCount64", 0, 1, 0, 0, NULL},
    {"_PetraTick64", 0, 1, 0, 0, NULL},
    {"_PetraQueryTime", 1, 1, 0, 0, NULL},
    {"GetLocalTime", 1, 0, P0, 0, NULL},
    {"GetSystemTime", 1, 0, P0, 0, NULL},
    {"GetSystemTimes", 3, 0, P0 | P1 | P2, 0, NULL},
    {"GetSystemTimeAdjustment", 3, 0, P0 | P1 | P2, 0, NULL},
    {"SystemTimeToFileTime", 2, 0, P0 | P1, 0, NULL},
    {"FileTimeToSystemTime", 2, 0, P0 | P1, 0, NULL},
    {"FileTimeToLocalFileTime", 2, 0, P0 | P1, 0, NULL},
    {"LocalFileTimeToFileTime", 2, 0, P0 | P1, 0, NULL},
    {"CompareFileTime", 2, 0, P0 | P1, 0, NULL},
    {"GetTimeZoneInformation", 1, 0, P0, 0, NULL},
    {"GetTimeZoneInformationForYear", 3, 0, P1 | P2, 0, NULL},
    {"GetDynamicTimeZoneInformation", 1, 0, P0, 0, NULL},
    {"CLRCreateInstance", 3, 0, P0 | P1 | P2, 0, NULL},
    {"SystemTimeToTzSpecificLocalTime", 3, 0, P0 | P1 | P2, 0, NULL},
    {"TzSpecificLocalTimeToSystemTime", 3, 0, P0 | P1 | P2, 0, NULL},
    {"MultiByteToWideChar", 6, 0, P2 | P4, 0, NULL},
    {"WideCharToMultiByte", 8, 0, P2 | P4 | P6 | P7, 0, NULL},
    {"GetACP", 0, 0, 0, 0, NULL},
    {"GetOEMCP", 0, 0, 0, 0, NULL},
    {"GetCPInfo", 2, 0, P1, 0, NULL},
    {"GetCPInfoExW", 3, 0, P2, 0, NULL},
    {"IsValidCodePage", 1, 0, 0, 0, NULL},
    {"IsValidLocale", 2, 0, 0, 0, NULL},
    {"IsValidLocaleName", 1, 0, P0, 0, NULL},
    {"GetUserDefaultLCID", 0, 0, 0, 0, NULL},
    {"GetSystemDefaultLCID", 0, 0, 0, 0, NULL},
    {"GetThreadLocale", 0, 0, 0, 0, NULL},
    {"SetThreadLocale", 1, 0, 0, 0, NULL},
    {"GetLocaleInfoA", 4, 0, P2, 0, NULL},
    {"GetLocaleInfoW", 4, 0, P2, 0, NULL},
    {"GetLocaleInfoEx", 4, 0, P0 | P2, 0, NULL},
    {"LCMapStringA", 6, 0, P2 | P4, 0, NULL},
    {"LCMapStringW", 6, 0, P2 | P4, 0, NULL},
    {"LCMapStringEx", 9, 0, P0 | P2 | P4 | P6 | P7, 0, NULL},
    {"CompareStringA", 6, 0, P2 | P4, 0, NULL},
    {"CompareStringW", 6, 0, P2 | P4, 0, NULL},
    {"CompareStringEx", 9, 0, P0 | P2 | P4 | P6 | P7, 0, NULL},
    {"CompareStringOrdinal", 5, 0, P0 | P2, 0, NULL},
    {"GetStringTypeA", 5, 0, P2 | P4, 0, NULL},
    {"GetStringTypeW", 4, 0, P1 | P3, 0, NULL},
    {"GetStringTypeExA", 5, 0, P2 | P4, 0, NULL},
    {"GetStringTypeExW", 5, 0, P2 | P4, 0, NULL},
    {"FormatMessageA", 7, 0, 0, 0, w64_format_message},
    {"FormatMessageW", 7, 0, 0, 0, w64_format_message},
    {"lstrlenA", 1, 0, P0, 0, NULL},
    {"lstrlenW", 1, 0, P0, 0, NULL},
    {"lstrcpyA", 2, 0, P0 | P1, 0, NULL},
    {"lstrcpyW", 2, 0, P0 | P1, 0, NULL},
    {"lstrcpynA", 3, 0, P0 | P1, 0, NULL},
    {"lstrcpynW", 3, 0, P0 | P1, 0, NULL},
    {"lstrcatA", 2, 0, P0 | P1, 0, NULL},
    {"lstrcatW", 2, 0, P0 | P1, 0, NULL},
    {"lstrcmpA", 2, 0, P0 | P1, 0, NULL},
    {"lstrcmpW", 2, 0, P0 | P1, 0, NULL},
    {"lstrcmpiA", 2, 0, P0 | P1, 0, NULL},
    {"lstrcmpiW", 2, 0, P0 | P1, 0, NULL},
    {"MulDiv", 3, 0, 0, 0, NULL},
    {"wsprintfA", 0, 0, 0, 0, w64_wsprintf_a}, /* __cdecl! */
    {"wsprintfW", 0, 0, 0, 0, w64_wsprintf_w}, /* __cdecl! */
    {"MessageBoxIndirectA", 1, 0, 0, 0, w64_msgbox_indirect},
    {"MessageBoxIndirectW", 1, 0, 0, 0, w64_msgbox_indirect},
    {"SendMessageTimeoutA", 7, 0, 0, 0, w64_send_msg_timeout},
    {"SendMessageTimeoutW", 7, 0, 0, 0, w64_send_msg_timeout},
    {"GetMessagePos", 0, 0, 0, 0, NULL},
    {"GetSystemMenu", 2, 0, 0, P0, NULL},
    {"FindWindowExA", 4, 0, P2 | P3, P0 | P1, NULL},
    {"FindWindowExW", 4, 0, P2 | P3, P0 | P1, NULL},
    {"LoadImageW", 6, 0, P0 | P1, 0, NULL},
    {"CreateBrushIndirect", 1, 0, P0, 0, NULL},
    {"RegEnumKeyW", 4, 0, P2, P0, NULL},
    {"IIDFromString", 2, 0, P0 | P1, 0, NULL},
    {"BCryptGenRandom", 4, 0, P1, 0, NULL},
    {"ProcessPrng", 2, 0, P0, 0, NULL},
    {"SystemFunction036", 2, 0, P0, 0, NULL},
    {"CryptGenRandom", 3, 0, P2, 0, NULL},

    /* Registry (advapi32) */
    {"RegOpenKeyA", 3, 0, 0, 0, w64_reg_open_create},
    {"RegOpenKeyW", 3, 0, 0, 0, w64_reg_open_create},
    {"RegOpenKeyExA", 5, 0, 0, 0, w64_reg_open_create},
    {"RegOpenKeyExW", 5, 0, 0, 0, w64_reg_open_create},
    {"RegCreateKeyA", 3, 0, 0, 0, w64_reg_open_create},
    {"RegCreateKeyExA", 9, 0, 0, 0, w64_reg_open_create},
    {"RegCreateKeyExW", 9, 0, 0, 0, w64_reg_open_create},
    {"RegCreateKeyW", 3, 0, 0, 0, w64_reg_open_create},
    {"RegQueryValueExA", 6, 0, P1 | P2 | P3 | P4 | P5, P0, NULL},
    {"RegQueryValueExW", 6, 0, P1 | P2 | P3 | P4 | P5, P0, NULL},
    {"RegSetValueExA", 6, 0, P1 | P4, P0, NULL},
    {"RegSetValueExW", 6, 0, P1 | P4, P0, NULL},
    {"RegDeleteValueA", 2, 0, P1, P0, NULL},
    {"RegDeleteValueW", 2, 0, P1, P0, NULL},
    {"RegDeleteKeyA", 2, 0, P1, P0, NULL},
    {"RegDeleteKeyW", 2, 0, P1, P0, NULL},
    {"RegCloseKey", 1, 0, 0, P0, NULL},

    /* User32 -- windows, messages, painting, input, dialogs, timers */
    {"RegisterClassA", 1, 0, 0, 0, w64_register_class},
    {"RegisterClassW", 1, 0, 0, 0, w64_register_class},
    {"RegisterClassExA", 1, 0, 0, 0, w64_register_class},
    {"RegisterClassExW", 1, 0, 0, 0, w64_register_class},
    {"UnregisterClassA", 2, 0, P0 | P1, 0, NULL},
    {"UnregisterClassW", 2, 0, P0 | P1, 0, NULL},
    {"CreateWindowExA", 12, 0, 0, 0, w64_create_window_ex},
    {"CreateWindowExW", 12, 0, 0, 0, w64_create_window_ex},
    {"DestroyWindow", 1, 0, 0, P0, NULL},
    {"ShowWindow", 2, 0, 0, P0, NULL},
    {"UpdateWindow", 1, 0, 0, P0, NULL},
    {"MoveWindow", 6, 0, 0, P0, NULL},
    {"SetWindowPos", 7, 0, 0, P0 | P1, NULL},
    {"GetClientRect", 2, 0, P1, P0, NULL},
    {"GetWindowRect", 2, 0, P1, P0, NULL},
    {"AdjustWindowRect", 3, 0, P0, 0, NULL},
    {"AdjustWindowRectEx", 4, 0, P0, 0, NULL},
    {"ClientToScreen", 2, 0, P1, P0, NULL},
    {"ScreenToClient", 2, 0, P1, P0, NULL},
    {"InvalidateRect", 3, 0, P1, P0, NULL},
    {"ValidateRect", 2, 0, P1, P0, NULL},
    {"BeginPaint", 2, 0, 0, 0, w64_begin_paint},
    {"EndPaint", 2, 0, 0, 0, w64_end_paint},
    {"GetDC", 1, 0, 0, P0, NULL},
    {"GetWindowDC", 1, 0, 0, P0, NULL},
    {"ReleaseDC", 2, 0, 0, P0, NULL},
    {"GetMessageA", 4, 0, 0, 0, w64_get_peek_msg},
    {"GetMessageW", 4, 0, 0, 0, w64_get_peek_msg},
    {"PeekMessageA", 5, 0, 0, 0, w64_get_peek_msg},
    {"PeekMessageW", 5, 0, 0, 0, w64_get_peek_msg},
    {"TranslateMessage", 1, 0, 0, 0, w64_trans_dispatch_msg},
    {"DispatchMessageA", 1, 0, 0, 0, w64_trans_dispatch_msg},
    {"DispatchMessageW", 1, 0, 0, 0, w64_trans_dispatch_msg},
    {"PostQuitMessage", 1, 0, 0, 0, NULL},
    {"PostMessageA", 4, 0, 0, P0, NULL},
    {"PostMessageW", 4, 0, 0, P0, NULL},
    {"SendMessageA", 4, 0, 0, 0, w64_msg_call},
    {"SendMessageW", 4, 0, 0, 0, w64_msg_call},
    {"DefWindowProcA", 4, 0, 0, 0, w64_msg_call},
    {"DefWindowProcW", 4, 0, 0, 0, w64_msg_call},
    {"CallWindowProcA", 5, 0, 0, 0, w64_call_wndproc},
    {"CallWindowProcW", 5, 0, 0, 0, w64_call_wndproc},
    {"SetWindowTextA", 2, 0, P1, P0, NULL},
    {"SetWindowTextW", 2, 0, P1, P0, NULL},
    {"GetWindowTextA", 3, 0, P1, P0, NULL},
    {"GetWindowTextW", 3, 0, P1, P0, NULL},
    {"GetWindowTextLengthA", 1, 0, 0, P0, NULL},
    {"GetWindowTextLengthW", 1, 0, 0, P0, NULL},
    {"GetWindowLongA", 2, 0, 0, P0, NULL},
    {"GetWindowLongW", 2, 0, 0, P0, NULL},
    {"GetWindowLongPtrA", 2, 0, 0, P0, NULL},
    {"GetWindowLongPtrW", 2, 0, 0, P0, NULL},
    {"SetWindowLongA", 3, 0, 0, 0, w64_set_window_long},
    {"SetWindowLongW", 3, 0, 0, 0, w64_set_window_long},
    {"SetWindowLongPtrA", 3, 0, 0, 0, w64_set_window_long},
    {"SetWindowLongPtrW", 3, 0, 0, 0, w64_set_window_long},
    {"SetTimer", 4, 0, 0, 0, w64_set_timer},
    {"KillTimer", 2, 0, 0, P0, NULL},
    {"GetSystemMetrics", 1, 0, 0, 0, NULL},
    {"GetSysColor", 1, 0, 0, 0, NULL},
    {"GetSysColorBrush", 1, 0, 0, 0, NULL},
    {"LoadCursorA", 2, 0, P0 | P1, 0, NULL},
    {"LoadCursorW", 2, 0, P0 | P1, 0, NULL},
    {"LoadIconA", 2, 0, P0 | P1, 0, NULL},
    {"LoadIconW", 2, 0, P0 | P1, 0, NULL},
    {"SetCursor", 1, 0, 0, 0, NULL},
    {"SetFocus", 1, 0, 0, P0, NULL},
    {"GetFocus", 0, 0, 0, 0, NULL},
    {"SetCapture", 1, 0, 0, P0, NULL},
    {"ReleaseCapture", 0, 0, 0, 0, NULL},
    {"SetForegroundWindow", 1, 0, 0, P0, NULL},
    {"GetForegroundWindow", 0, 0, 0, 0, NULL},
    {"GetActiveWindow", 0, 0, 0, 0, NULL},
    {"GetLastActivePopup", 1, 0, 0, P0, NULL},
    {"GetDesktopWindow", 0, 0, 0, 0, NULL},
    {"GetParent", 1, 0, 0, P0, NULL},
    {"IsWindow", 1, 0, 0, P0, NULL},
    {"IsWindowVisible", 1, 0, 0, P0, NULL},
    {"IsWindowEnabled", 1, 0, 0, P0, NULL},
    {"EnableWindow", 2, 0, 0, P0, NULL},
    {"MessageBoxA", 4, 0, P1 | P2, P0, NULL},
    {"MessageBoxW", 4, 0, P1 | P2, P0, NULL},
    {"FillRect", 3, 0, P1, 0, NULL},
    {"FrameRect", 3, 0, P1, 0, NULL},
    {"DrawTextA", 5, 0, P1 | P3, 0, NULL},
    {"DrawTextW", 5, 0, P1 | P3, 0, NULL},
    {"DrawTextExA", 6, 0, P1 | P3 | P5, 0, NULL},
    {"DrawTextExW", 6, 0, P1 | P3 | P5, 0, NULL},
    {"GetPropA", 2, 0, P1, P0, NULL},
    {"GetPropW", 2, 0, P1, P0, NULL},
    {"SetPropA", 3, 0, P1, P0, NULL},
    {"SetPropW", 3, 0, P1, P0, NULL},
    {"RemovePropA", 2, 0, P1, P0, NULL},
    {"RemovePropW", 2, 0, P1, P0, NULL},
    {"GetCursorPos", 1, 0, P0, 0, NULL},
    {"GetKeyState", 1, 0, 0, 0, NULL},
    {"GetAsyncKeyState", 1, 0, 0, 0, NULL},
    {"GetKeyboardState", 1, 0, P0, 0, NULL},
    {"SetKeyboardState", 1, 0, P0, 0, NULL},
    {"EnumWindows", 2, 0, 0, 0, w64_enum_windows},
    {"WaitMessage", 0, 0, 0, 0, NULL},
    {"MsgWaitForMultipleObjects", 5, 0, 0, 0, w64_wait_multiple},
    {"MsgWaitForMultipleObjectsEx", 5, 0, 0, 0, w64_wait_multiple},
    {"SetProcessDPIAware", 0, 0, 0, 0, NULL},
    {"GetWindowThreadProcessId", 2, 0, P1, P0, NULL},
    {"FindWindowA", 2, 0, P0 | P1, 0, NULL},
    {"FindWindowW", 2, 0, P0 | P1, 0, NULL},

    /* GDI32 */
    {"CreateCompatibleDC", 1, 0, 0, 0, NULL},
    {"DeleteDC", 1, 0, 0, 0, NULL},
    {"SaveDC", 1, 0, 0, 0, NULL},
    {"RestoreDC", 2, 0, 0, 0, NULL},
    {"SelectObject", 2, 0, 0, 0, NULL},
    {"DeleteObject", 1, 0, 0, 0, NULL},
    {"GetStockObject", 1, 0, 0, 0, NULL},
    {"GetObjectA", 3, 0, 0, 0, w64_get_object},
    {"GetObjectW", 3, 0, 0, 0, w64_get_object},
    {"GetObjectType", 1, 0, 0, 0, NULL},
    {"CreateSolidBrush", 1, 0, 0, 0, NULL},
    {"CreatePen", 3, 0, 0, 0, NULL},
    {"CreateFontA", 14, 0, P13, 0, NULL},
    {"CreateFontW", 14, 0, P13, 0, NULL},
    {"CreateFontIndirectA", 1, 0, P0, 0, NULL},
    {"CreateFontIndirectW", 1, 0, P0, 0, NULL},
    {"CreateCompatibleBitmap", 3, 0, 0, 0, NULL},
    {"CreateDIBSection", 6, 0, 0, 0, w64_create_dib_section},
    {"BitBlt", 9, 0, 0, 0, NULL},
    {"StretchBlt", 11, 0, 0, 0, NULL},
    {"StretchDIBits", 13, 0, P9 | P10, 0, NULL},
    {"SetDIBitsToDevice", 12, 0, P9 | P10, 0, NULL},
    {"PatBlt", 6, 0, 0, 0, NULL},
    {"Rectangle", 5, 0, 0, 0, NULL},
    {"Ellipse", 5, 0, 0, 0, NULL},
    {"RoundRect", 7, 0, 0, 0, NULL},
    {"MoveToEx", 4, 0, P3, 0, NULL},
    {"LineTo", 3, 0, 0, 0, NULL},
    {"SetPixel", 4, 0, 0, 0, NULL},
    {"GetPixel", 3, 0, 0, 0, NULL},
    {"SetTextColor", 2, 0, 0, 0, NULL},
    {"SetBkColor", 2, 0, 0, 0, NULL},
    {"SetBkMode", 2, 0, 0, 0, NULL},
    {"TextOutA", 5, 0, P3, 0, NULL},
    {"TextOutW", 5, 0, P3, 0, NULL},
    {"ExtTextOutA", 8, 0, P4 | P5 | P7, 0, NULL},
    {"ExtTextOutW", 8, 0, P4 | P5 | P7, 0, NULL},
    {"GetTextExtentPoint32A", 4, 0, P1 | P3, 0, NULL},
    {"GetTextExtentPoint32W", 4, 0, P1 | P3, 0, NULL},
    {"GetTextMetricsA", 2, 0, P1, 0, NULL},
    {"GetTextMetricsW", 2, 0, P1, 0, NULL},
    {"GetDeviceCaps", 2, 0, 0, 0, NULL},
    {"SelectClipRgn", 2, 0, 0, 0, NULL},
    {"CreateRectRgn", 4, 0, 0, 0, NULL},
    {"IntersectClipRect", 5, 0, 0, 0, NULL},
    {"GdiFlush", 0, 0, 0, 0, NULL},

    /* WinSock2 / WinMM / Shell32 / OLE32 basics */
    {"WSAStartup", 2, 0, P1, 0, NULL},
    {"WSACleanup", 0, 0, 0, 0, NULL},
    {"WSAGetLastError", 0, 0, 0, 0, NULL},
    {"WSASetLastError", 1, 0, 0, 0, NULL},
    {"socket", 3, 0, 0, 0, NULL},
    {"closesocket", 1, 0, 0, 0, NULL},
    {"bind", 3, 0, P1, 0, NULL},
    {"listen", 2, 0, 0, 0, NULL},
    {"accept", 3, 0, P1 | P2, 0, NULL},
    {"connect", 3, 0, P1, 0, NULL},
    {"send", 4, 0, P1, 0, NULL},
    {"recv", 4, 0, P1, 0, NULL},
    {"sendto", 6, 0, P1 | P4, 0, NULL},
    {"recvfrom", 6, 0, P1 | P4 | P5, 0, NULL},
    {"shutdown", 2, 0, 0, 0, NULL},
    {"setsockopt", 5, 0, P3, 0, NULL},
    {"getsockopt", 5, 0, P3 | P4, 0, NULL},
    {"htons", 1, 0, 0, 0, NULL},
    {"htonl", 1, 0, 0, 0, NULL},
    {"ntohs", 1, 0, 0, 0, NULL},
    {"ntohl", 1, 0, 0, 0, NULL},
    {"timeGetTime", 0, 0, 0, 0, NULL},
    {"CoInitialize", 1, 0, P0, 0, NULL},
    {"CoInitializeEx", 2, 0, P0, 0, NULL},
    {"CoUninitialize", 0, 0, 0, 0, NULL},
    {"CoCreateGuid", 1, 0, P0, 0, NULL},
    {"SHGetFolderPathA", 5, 0, P4, 0, NULL},
    {"SHGetFolderPathW", 5, 0, P4, 0, NULL},
    {"PathFileExistsA", 1, 0, P0, 0, NULL},
    {"PathFileExistsW", 1, 0, P0, 0, NULL},

    /* Additional kernel32 / IOCP / volume / thread-context */
    {"CreateIoCompletionPort", 4, 0, 0, P0 | P1, NULL},
    {"GetQueuedCompletionStatus", 5, 0, 0, 0, w64_gqcs},
    {"PostQueuedCompletionStatus", 4, 0, P3, P0, NULL},
    {"Beep", 2, 0, 0, 0, NULL},
    {"GetDiskFreeSpaceA", 5, 0, P0 | P1 | P2 | P3 | P4, 0, NULL},
    {"EnumSystemLocalesA", 2, 0, P0, 0, NULL},
    {"GetVolumeInformationA", 8, 0, P0 | P1 | P3 | P4 | P5 | P6, 0, NULL},
    {"DeviceIoControl", 8, 0, P2 | P4 | P6 | P7, P0, NULL},
    {"GetThreadContext", 2, 0, P1, P0, NULL},
    {"SetThreadContext", 2, 0, P1, P0, NULL},
    {"SetProcessAffinityMask", 2, 0, 0, P0, NULL},

    /* Additional advapi32 */
    {"FreeSid", 1, 0, P0, 0, NULL},
    {"SetSecurityInfo", 7, 0, P3 | P4 | P5 | P6, P0, NULL},
    {"GetTokenInformation", 5, 0, P2 | P4, P0, NULL},
    {"OpenProcessToken", 3, 0, 0, 0, w64_open_proc_token},
    {"OpenThreadToken", 4, 0, 0, 0, w64_open_thread_token},
    {"CheckTokenMembership", 3, 0, P1 | P2, P0, NULL},
    {"AllocateAndInitializeSid", 11, 0, 0, 0, w64_alloc_sid},
    {"AllocateLocallyUniqueId", 1, 0, P0, 0, NULL},
    {"RegQueryInfoKeyA", 12, 0, P1 | P2 | P3 | P4 | P5 | P6 | P7 | P8 | P9 | P10 | P11, P0, NULL},
    {"RegFlushKey", 1, 0, 0, P0, NULL},
    {"RegEnumKeyExA", 8, 0, P2 | P3 | P4 | P5 | P6 | P7, P0, NULL},
    {"RegEnumKeyExW", 8, 0, P2 | P3 | P4 | P5 | P6 | P7, P0, NULL},
    {"RegEnumValueA", 8, 0, P1 | P2 | P3 | P4 | P5 | P6 | P7, P0, NULL},
    {"RegEnumValueW", 8, 0, P1 | P2 | P3 | P4 | P5 | P6 | P7, P0, NULL},
    {"RegNotifyChangeKeyValue", 5, 0, 0, P0 | P3, NULL},

    /* Additional user32 */
    {"SetMenu", 2, 0, 0, P0, NULL},
    {"GetMenu", 1, 0, 0, P0, NULL},
    {"CreateMenu", 0, 0, 0, 0, NULL},
    {"CreatePopupMenu", 0, 0, 0, 0, NULL},
    {"DestroyMenu", 1, 0, 0, 0, NULL},
    {"DeleteMenu", 3, 0, 0, 0, NULL},
    {"GetMenuItemCount", 1, 0, 0, 0, NULL},
    {"GetMenuItemID", 2, 0, 0, 0, NULL},
    {"GetMenuState", 3, 0, 0, 0, NULL},
    {"GetMenuItemInfoA", 4, 0, 0, 0, w64_get_menu_item_info_a},
    {"GetMenuItemInfoW", 4, 0, 0, 0, w64_get_menu_item_info_w},
    {"SetMenuItemInfoA", 4, 0, 0, 0, w64_set_menu_item_info_a},
    {"SetMenuItemInfoW", 4, 0, 0, 0, w64_set_menu_item_info_w},
    {"InsertMenuItemA", 4, 0, 0, 0, w64_insert_menu_item_a},
    {"InsertMenuItemW", 4, 0, 0, 0, w64_insert_menu_item_w},
    {"AppendMenuA", 4, 0, 0, 0, w64_append_menu},
    {"AppendMenuW", 4, 0, 0, 0, w64_append_menu},
    {"InsertMenuA", 5, 0, 0, 0, w64_insert_or_modify_menu},
    {"InsertMenuW", 5, 0, 0, 0, w64_insert_or_modify_menu},
    {"ModifyMenuA", 5, 0, 0, 0, w64_insert_or_modify_menu},
    {"ModifyMenuW", 5, 0, 0, 0, w64_insert_or_modify_menu},
    {"CheckMenuItem", 3, 0, 0, 0, NULL},
    {"CheckMenuRadioItem", 5, 0, 0, 0, NULL},
    {"EnableMenuItem", 3, 0, 0, 0, NULL},
    {"GetSubMenu", 2, 0, 0, 0, NULL},
    {"RemoveMenu", 3, 0, 0, 0, NULL},
    {"SetMenuItemBitmaps", 5, 0, 0, 0, NULL},
    {"GetMenuCheckMarkDimensions", 0, 0, 0, 0, NULL},
    {"GetMenuInfo", 2, 0, 0, 0, w64_get_menu_info},
    {"SetMenuInfo", 2, 0, 0, 0, w64_set_menu_info},
    {"SetMenuDefaultItem", 3, 0, 0, 0, NULL},
    {"HiliteMenuItem", 4, 0, 0, P0, NULL},
    {"TrackPopupMenu", 7, 0, P6, P0 | P5, NULL},
    {"TrackPopupMenuEx", 6, 0, P5, P0 | P4, NULL},
    {"DrawMenuBar", 1, 0, 0, P0, NULL},
    {"LoadMenuA", 2, 0, P0 | P1, 0, NULL},
    {"LoadMenuW", 2, 0, P0 | P1, 0, NULL},
    {"LoadBitmapW", 2, 0, P0 | P1, 0, NULL},
    {"LoadAcceleratorsA", 2, 0, P0 | P1, 0, NULL},
    {"LoadAcceleratorsW", 2, 0, P0 | P1, 0, NULL},
    {"TranslateAcceleratorW", 3, 0, 0, 0, w64_translate_accelerator},
    {"GetDialogBaseUnits", 0, 0, 0, 0, NULL},
    {"MapDialogRect", 2, 0, P1, P0, NULL},
    {"CheckDlgButton", 3, 0, 0, P0, NULL},
    {"IsDlgButtonChecked", 2, 0, 0, P0, NULL},
    {"CheckRadioButton", 4, 0, 0, P0, NULL},
    {"SendDlgItemMessageA", 5, 0, 0, 0, w64_send_dlg_item_msg},
    {"SendDlgItemMessageW", 5, 0, 0, 0, w64_send_dlg_item_msg},
    {"ChildWindowFromPoint", 3, 0, 0, 0, w64_child_win_from_pt},
    {"ChildWindowFromPointEx", 4, 0, 0, 0, w64_child_win_from_pt_ex},
    {"GetClassInfoA", 3, 0, 0, 0, w64_get_class_info},
    {"GetClassInfoW", 3, 0, 0, 0, w64_get_class_info},
    {"GetCapture", 0, 0, 0, 0, NULL},
    {"MapVirtualKeyW", 2, 0, 0, 0, NULL},
    {"MonitorFromWindow", 2, 0, 0, P0, NULL},
    {"RegisterClipboardFormatA", 1, 0, P0, 0, NULL},
    {"RegisterClipboardFormatW", 1, 0, P0, 0, NULL},
    {"SystemParametersInfoA", 4, 0, P2, 0, NULL},
    {"SystemParametersInfoW", 4, 0, P2, 0, NULL},
    {"CreateDialogIndirectParamA", 5, 0, P0 | P1 | P3, P2, NULL},
    {"CreateDialogIndirectParamW", 5, 0, P0 | P1 | P3, P2, NULL},
    {"CreateDialogParamA", 5, 0, P0 | P1 | P3, P2, NULL},
    {"CreateDialogParamW", 5, 0, P0 | P1 | P3, P2, NULL},
    {"DialogBoxParamA", 5, 0, P0 | P1 | P3, P2, NULL},
    {"DialogBoxParamW", 5, 0, P0 | P1 | P3, P2, NULL},
    {"DialogBoxIndirectParamA", 5, 0, P0 | P1 | P3, P2, NULL},
    {"DialogBoxIndirectParamW", 5, 0, P0 | P1 | P3, P2, NULL},
    {"EndDialog", 2, 0, 0, P0, NULL},
    {"GetDlgItem", 2, 0, 0, P0, NULL},
    {"GetDlgItemTextA", 4, 0, P2, P0, NULL},
    {"GetDlgItemTextW", 4, 0, P2, P0, NULL},
    {"SetDlgItemTextA", 3, 0, P2, P0, NULL},
    {"SetDlgItemTextW", 3, 0, P2, P0, NULL},
    {"IsDialogMessageA", 2, 0, 0, 0, w64_is_dialog_message},
    {"IsDialogMessageW", 2, 0, 0, 0, w64_is_dialog_message},
    {"ExitWindowsEx", 2, 0, 0, 0, NULL},
    {"GetWindow", 2, 0, 0, P0, NULL},
    {"GetWindowInfo", 2, 0, P1, P0, NULL},
    {"IsWindowUnicode", 1, 0, 0, P0, NULL},
    {"OpenClipboard", 1, 0, 0, P0, NULL},
    {"CloseClipboard", 0, 0, 0, 0, NULL},
    {"EmptyClipboard", 0, 0, 0, 0, NULL},
    {"SetClipboardData", 2, 0, P1, 0, NULL},
    {"GetClipboardData", 1, 0, 0, 0, NULL},
    {"SetScrollInfo", 4, 0, P2, P0, NULL},
    {"GetScrollInfo", 3, 0, P2, P0, NULL},
    {"SetScrollPos", 4, 0, 0, P0, NULL},
    {"GetScrollPos", 2, 0, 0, P0, NULL},
    {"SetScrollRange", 5, 0, 0, P0, NULL},
    {"GetScrollRange", 4, 0, P2 | P3, P0, NULL},
    {"ShowScrollBar", 3, 0, 0, P0, NULL},
    {"ShowCursor", 1, 0, 0, 0, NULL},
    {"SetCursorPos", 2, 0, 0, 0, NULL},
    {"ClipCursor", 1, 0, P0, 0, NULL},
    {"DestroyIcon", 1, 0, 0, 0, NULL},
    {"DestroyCursor", 1, 0, 0, 0, NULL},
    {"CreateIcon", 7, 0, P5 | P6, 0, NULL},
    {"CreateIconIndirect", 1, 0, 0, 0, w64_create_icon_indirect},
    {"CreateIconFromResource", 4, 0, P0, 0, NULL},
    {"CreateIconFromResourceEx", 7, 0, P0, 0, NULL},
    {"GetIconInfo", 2, 0, 0, 0, w64_get_icon_info},
    {"GetIconInfoExA", 2, 0, 0, 0, w64_get_icon_info_ex_a},
    {"GetIconInfoExW", 2, 0, 0, 0, w64_get_icon_info_ex_w},
    {"CopyImage", 5, 0, 0, 0, NULL},
    {"DrawIcon", 4, 0, 0, 0, NULL},
    {"DrawIconEx", 9, 0, 0, 0, NULL},
    {"LoadImageA", 6, 0, P0 | P1, 0, NULL},
    {"LoadBitmapA", 2, 0, P0 | P1, 0, NULL},
    {"TrackMouseEvent", 1, 0, 0, 0, w64_track_mouse_event},
    {"CreateCaret", 4, 0, 0, P0, NULL},
    {"DestroyCaret", 0, 0, 0, 0, NULL},
    {"ShowCaret", 1, 0, 0, P0, NULL},
    {"HideCaret", 1, 0, 0, P0, NULL},
    {"SetCaretPos", 2, 0, 0, 0, NULL},
    {"GetCaretPos", 1, 0, P0, 0, NULL},
    {"GetCaretBlinkTime", 0, 0, 0, 0, NULL},
    {"SetCaretBlinkTime", 1, 0, 0, 0, NULL},
    {"LoadStringA", 4, 0, P0 | P2, 0, NULL},
    {"LoadStringW", 4, 0, P0 | P2, 0, NULL},
    {"GetClassLongA", 2, 0, 0, 0, w64_class_long},
    {"GetClassLongW", 2, 0, 0, 0, w64_class_long},
    {"SetClassLongA", 3, 0, 0, 0, w64_class_long},
    {"SetClassLongW", 3, 0, 0, 0, w64_class_long},
    {"GetClassNameA", 3, 0, P1, P0, NULL},
    {"GetClassNameW", 3, 0, P1, P0, NULL},
    {"RealGetWindowClassW", 3, 0, P1, P0, NULL},
    {"PetraUiTreeQuery", 3, 0, P1, 0, NULL},
    {"InvertRect", 2, 0, P1, 0, NULL},
    {"WaitForInputIdle", 2, 0, 0, P0, NULL},
    {"MapWindowPoints", 4, 0, P2, P0 | P1, NULL},
    {"MonitorFromRect", 2, 0, P0, 0, NULL},
    {"MonitorFromPoint", 3, 0, 0, 0, NULL},
    {"GetMonitorInfoA", 2, 0, P1, 0, NULL},
    {"GetMonitorInfoW", 2, 0, P1, 0, NULL},
    {"EnumDisplayMonitors", 4, 0, P1 | P2, 0, NULL},
    {"EnumDisplaySettingsA", 3, 0, P0 | P2, 0, NULL},
    {"EnumDisplaySettingsW", 3, 0, P0 | P2, 0, NULL},
    {"EnumDisplayDevicesA", 4, 0, P0 | P2, 0, NULL},
    {"ChangeDisplaySettingsExA", 5, 0, P0 | P1 | P4, P2, NULL},
    {"ChangeDisplaySettingsExW", 5, 0, P0 | P1 | P4, P2, NULL},
    {"GetDisplayConfigBufferSizes", 3, 0, P1 | P2, 0, NULL},
    {"QueryDisplayConfig", 6, 0, P1 | P2 | P3 | P4 | P5, 0, NULL},
    {"DisplayConfigGetDeviceInfo", 1, 0, P0, 0, NULL},
    {"MessageBeep", 1, 0, 0, 0, NULL},
    {"WindowFromPoint", 2, 0, 0, 0, NULL},
    {"SetWindowPlacement", 2, 0, P1, P0, NULL},
    {"GetWindowPlacement", 2, 0, P1, P0, NULL},
    {"BringWindowToTop", 1, 0, 0, P0, NULL},
    {"CreateAcceleratorTableA", 2, 0, P0, 0, NULL},
    {"CreateAcceleratorTableW", 2, 0, P0, 0, NULL},
    {"CopyAcceleratorTableW", 3, 0, P1, 0, NULL},
    {"DestroyAcceleratorTable", 1, 0, 0, 0, NULL},
    {"TranslateAcceleratorA", 3, 0, 0, 0, w64_translate_accelerator},
    {"ScrollWindow", 5, 0, P3 | P4, P0, NULL},
    {"BeginDeferWindowPos", 1, 0, 0, 0, NULL},
    {"DeferWindowPos", 8, 0, 0, P1 | P2, NULL},
    {"EndDeferWindowPos", 1, 0, 0, 0, NULL},
    {"GetUpdateRgn", 3, 0, 0, P0, NULL},
    {"GetScrollBarInfo", 3, 0, P2, P0, NULL},
    {"GetMenuStringA", 5, 0, P2, 0, NULL},
    {"GetMenuStringW", 5, 0, P2, 0, NULL},
    {"GetMenuBarInfo", 4, 0, 0, 0, w64_get_menu_bar_info},
    {"LockWindowUpdate", 1, 0, 0, P0, NULL},
    {"mouse_event", 5, 0, 0, 0, NULL},
    {"OffsetWindowOrgEx", 4, 0, P3, 0, NULL},
    {"CreateHatchBrush", 2, 0, 0, 0, NULL},
    {"GetTextExtentExPointA", 7, 0, P1 | P4 | P5 | P6, 0, NULL},
    {"GetTextExtentExPointW", 7, 0, P1 | P4 | P5 | P6, 0, NULL},
    {"GetROP2", 1, 0, 0, 0, NULL},
    {"ImageList_Remove", 2, 0, 0, 0, NULL},
    {"ImageList_SetIconSize", 3, 0, 0, 0, NULL},
    {"ImageList_GetIcon", 3, 0, 0, 0, NULL},
    {"ImageList_GetImageInfo", 3, 0, P2, 0, NULL},
    {"BeginBufferedAnimation", 8, 0, P2 | P4 | P5 | P6 | P7, P0, NULL},
    {"EndBufferedAnimation", 2, 0, 0, 0, NULL},
    {"BufferedPaintRenderAnimation", 2, 0, 0, P0, NULL},
    {"BufferedPaintStopAllAnimations", 1, 0, 0, P0, NULL},
    {"DrawThemeParentBackground", 3, 0, P2, P0, NULL},
    {"ImmSetCompositionStringW", 6, 0, P2 | P4, 0, NULL},
    {"ImmEscapeW", 4, 0, P3, 0, NULL},
    {"FindFirstStreamW", 4, 0, P0 | P2, 0, NULL},
    {"GetApplicationRestartSettings", 4, 0, P1 | P2 | P3, P0, NULL},
    {"UnregisterApplicationRestart", 0, 0, 0, 0, NULL},
    {"DwmGetColorizationColor", 2, 0, P0 | P1, 0, NULL},
    {"PrintDlgW", 1, 0, P0, 0, NULL},
    {"GetAdaptersAddresses", 5, 0, P2 | P3 | P4, 0, NULL},
    {"IsZoomed", 1, 0, 0, P0, NULL},
    {"IsIconic", 1, 0, 0, P0, NULL},
    {"MapVirtualKeyA", 2, 0, 0, 0, NULL},
    {"SendInput", 3, 0, 0, 0, w64_send_input},
    {"GetKeyboardLayout", 1, 0, 0, 0, NULL},
    {"SetParent", 2, 0, 0, P0 | P1, NULL},
    {"GetDCEx", 3, 0, 0, P0, NULL},

    /* Additional gdi32 */
    {"CombineRgn", 4, 0, 0, 0, NULL},
    {"CreateRectRgnIndirect", 1, 0, P0, 0, NULL},
    {"FillRgn", 3, 0, 0, 0, NULL},
    {"ChoosePixelFormat", 2, 0, P1, 0, NULL},
    {"DescribePixelFormat", 4, 0, P3, 0, NULL},
    {"GetPixelFormat", 1, 0, 0, 0, NULL},
    {"SetPixelFormat", 3, 0, P2, 0, NULL},
    {"SetViewportOrgEx", 4, 0, P3, 0, NULL},
    {"OffsetViewportOrgEx", 4, 0, P3, 0, NULL},
    {"GetDeviceGammaRamp", 2, 0, P1, 0, NULL},
    {"SetDeviceGammaRamp", 2, 0, P1, 0, NULL},
    {"CreateDIBitmap", 6, 0, P1 | P3 | P4, 0, NULL},
    {"CreateBitmap", 5, 0, P4, 0, NULL},
    {"SetMapMode", 2, 0, 0, 0, NULL},
    {"GetBkColor", 1, 0, 0, 0, NULL},

    /* Additional ws2_32 / wsock32 (ordinals resolve automatically via matching fn pointer) */
    {"getpeername", 3, 0, P1 | P2, 0, NULL},
    {"getsockname", 3, 0, P1 | P2, 0, NULL},
    {"ioctlsocket", 3, 0, P2, 0, NULL},
    {"inet_addr", 1, 0, P0, 0, NULL},
    {"inet_ntoa", 1, 0, 0, 0, NULL},
    {"select", 5, 0, P1 | P2 | P3 | P4, 0, NULL},
    {"__WSAFDIsSet", 2, 0, P1, 0, NULL},
    {"gethostbyname", 1, 0, P0, 0, NULL},
    {"gethostbyaddr", 3, 0, P0, 0, NULL},
    {"getservbyname", 2, 0, P0 | P1, 0, NULL},
    {"getservbyport", 2, 0, P1, 0, NULL},
    {"gethostname", 2, 0, P0, 0, NULL},

    /* comctl32, imm32, shell32, winmm, msacm32, wininet, setupapi */
    {"InitCommonControlsEx", 1, 0, P0, 0, NULL},
    {"_TrackMouseEvent", 1, 0, 0, 0, w64_track_mouse_event},
    {"ImageList_Create", 5, 0, 0, 0, NULL},
    {"ImageList_Destroy", 1, 0, 0, 0, NULL},
    {"ImageList_Add", 3, 0, 0, 0, NULL},
    {"ImageList_GetImageCount", 1, 0, 0, 0, NULL},
    {"ImageList_Replace", 4, 0, 0, 0, NULL},
    {"ImageList_BeginDrag", 4, 0, 0, 0, NULL},
    {"ImageList_EndDrag", 0, 0, 0, 0, NULL},
    {"ImageList_DragEnter", 3, 0, 0, P0, NULL},
    {"ImageList_DragLeave", 1, 0, 0, P0, NULL},
    {"ImageList_DragMove", 2, 0, 0, 0, NULL},
    {"ImageList_DragShowNolock", 1, 0, 0, 0, NULL},
    {"ImmGetContext", 1, 0, 0, P0, NULL},
    {"ImmReleaseContext", 2, 0, 0, P0, NULL},
    {"ImmAssociateContext", 2, 0, 0, P0, NULL},
    {"ImmAssociateContextEx", 3, 0, 0, P0, NULL},
    {"ImmNotifyIME", 4, 0, 0, 0, NULL},
    {"ImmGetCompositionStringA", 4, 0, P2, 0, NULL},
    {"ImmGetConversionStatus", 3, 0, P1 | P2, 0, NULL},
    {"ImmSetConversionStatus", 3, 0, 0, 0, NULL},
    {"ImmGetCandidateListA", 4, 0, P2, 0, NULL},
    {"ShellExecuteA", 6, 0, P1 | P2 | P3 | P4, P0, NULL},
    {"ShellExecuteExA", 1, 0, P0, 0, NULL},
    {"ShellExecuteExW", 1, 0, P0, 0, NULL},
    {"SHCreateDirectoryExA", 3, 0, P1 | P2, P0, NULL},
    {"SHCreateDirectoryExW", 3, 0, P1 | P2, P0, NULL},
    {"SHGetPathFromIDListW", 2, 0, P0 | P1, 0, NULL},
    {"SHBrowseForFolderA", 1, 0, 0, 0, w64_browse_for_folder},
    {"SHBrowseForFolderW", 1, 0, 0, 0, w64_browse_for_folder},
    {"SHGetSpecialFolderLocation", 3, 0, 0, 0, w64_sh_get_special_folder_loc},
    {"SHCloneSpecialIDList", 3, 0, 0, P0, NULL},
    {"SHGetKnownFolderPath", 4, 0, 0, 0, w64_sh_get_known_folder_path},
    {"SHAutoComplete", 2, 0, 0, P0, NULL},
    {"RegDeleteKeyExA", 4, 0, P1, P0, NULL},
    {"RegDeleteKeyExW", 4, 0, P1, P0, NULL},
    {"SHGetSpecialFolderPathW", 4, 0, P1, P0, NULL},
    {"SHGetDesktopFolder", 1, 0, 0, 0, w64_sh_get_desktop_folder},
    {"SHGetFileInfoW", 5, 0, P0 | P2, 0, NULL},
    {"SHFileOperationW", 1, 0, P0, 0, NULL},
    {"ShellExecuteW", 6, 0, P1 | P2 | P3 | P4, P0, NULL},
    {"ExtractIconExA", 5, 0, P0 | P2 | P3, 0, NULL},
    {"ExtractIconExW", 5, 0, P0 | P2 | P3, 0, NULL},
    {"GetFileSecurityW", 5, 0, P0 | P2 | P4, 0, NULL},
    {"SetFileSecurityW", 3, 0, P0 | P2, 0, NULL},
    {"LookupAccountNameW", 7, 0, P0 | P1 | P2 | P3 | P4 | P5 | P6, 0, NULL},
    {"LsaOpenPolicy", 4, 0, P0 | P1 | P3, 0, NULL},
    {"LsaAddAccountRights", 4, 0, P1 | P2, 0, NULL},
    {"LsaClose", 1, 0, 0, 0, NULL},
    {"CreateStatusWindowW", 4, 0, P1, P2, NULL},
    {"CreateToolbarEx", 13, 0, P6, P0, NULL},
    {"ImageList_AddMasked", 3, 0, 0, 0, NULL},
    {"ImageList_ReplaceIcon", 3, 0, 0, 0, NULL},
    {"PropertySheetW", 1, 0, P0, 0, NULL},
    {"CommDlgExtendedError", 0, 0, 0, 0, NULL},
    {"GetOpenFileNameA", 1, 0, 0, 0, w64_open_save_file_name},
    {"GetOpenFileNameW", 1, 0, 0, 0, w64_open_save_file_name},
    {"GetSaveFileNameA", 1, 0, 0, 0, w64_open_save_file_name},
    {"GetSaveFileNameW", 1, 0, 0, 0, w64_open_save_file_name},
    {"OleUninitialize", 0, 0, 0, 0, NULL},
    {"DoDragDrop", 4, 0, P0 | P1 | P3, 0, NULL},
    {"RegisterDragDrop", 2, 0, P1, P0, NULL},
    {"RevokeDragDrop", 1, 0, 0, P0, NULL},
    {"ReleaseStgMedium", 1, 0, P0, 0, NULL},
    {"SysAllocStringByteLen", 2, 0, P0, 0, NULL},
    {"SysStringByteLen", 1, 0, P0, 0, NULL},
    {"GetErrorInfo", 2, 0, 0, 0, w64_get_error_info},
    {"LookupPrivilegeValueA", 3, 0, P0 | P1 | P2, 0, NULL},
    {"LookupPrivilegeValueW", 3, 0, P0 | P1 | P2, 0, NULL},
    {"AdjustTokenPrivileges", 6, 0, P2 | P4 | P5, P0, NULL},
    {"FindExecutableA", 3, 0, P0 | P1 | P2, 0, NULL},
    {"joyGetNumDevs", 0, 0, 0, 0, NULL},
    {"joyGetDevCapsA", 3, 0, P1, 0, NULL},
    {"joyGetPosEx", 2, 0, P1, 0, NULL},
    {"mixerGetNumDevs", 0, 0, 0, 0, NULL},
    {"mixerOpen", 5, 0, P0, 0, NULL},
    {"mixerClose", 1, 0, 0, 0, NULL},
    {"mixerGetLineInfoA", 3, 0, P1, 0, NULL},
    {"mixerGetLineControlsA", 3, 0, P1, 0, NULL},
    {"mixerGetControlDetailsA", 3, 0, P1, 0, NULL},
    {"mixerSetControlDetails", 3, 0, P1, 0, NULL},
    {"waveInOpen", 6, 0, P0 | P2, 0, NULL},
    {"waveInClose", 1, 0, 0, 0, NULL},
    {"waveInReset", 1, 0, 0, 0, NULL},
    {"waveInStart", 1, 0, 0, 0, NULL},
    {"waveInPrepareHeader", 3, 0, P1, 0, NULL},
    {"waveInUnprepareHeader", 3, 0, P1, 0, NULL},
    {"waveInAddBuffer", 3, 0, P1, 0, NULL},
    {"mciGetErrorStringA", 3, 0, P1, 0, NULL},
    {"mciSendCommandA", 4, 0, 0, 0, NULL},
    {"acmStreamClose", 2, 0, 0, 0, NULL},
    {"acmStreamPrepareHeader", 3, 0, P1, 0, NULL},
    {"acmStreamUnprepareHeader", 3, 0, P1, 0, NULL},
    {"acmStreamConvert", 3, 0, P1, 0, NULL},
    {"acmStreamSize", 4, 0, P2, 0, NULL},
    {"acmFormatSuggest", 5, 0, P1 | P2, 0, NULL},
    {"OpenFile", 3, 0, P0 | P1, 0, NULL},
    {"RegEnumKeyA", 4, 0, P2, P0, NULL},
    {"CharLowerBuffA", 2, 0, P0, 0, NULL},
    {"CharLowerBuffW", 2, 0, P0, 0, NULL},
    {"CharUpperBuffA", 2, 0, P0, 0, NULL},
    {"CharUpperBuffW", 2, 0, P0, 0, NULL},
    {"CharUpperA", 1, 0, P0, 0, NULL},
    {"CharUpperW", 1, 0, P0, 0, NULL},
    {"CharLowerA", 1, 0, P0, 0, NULL},
    {"CharLowerW", 1, 0, P0, 0, NULL},
    {"CharNextA", 1, 0, P0, 0, NULL},
    {"CharNextW", 1, 0, P0, 0, NULL},
    {"CharPrevA", 2, 0, P0 | P1, 0, NULL},
    {"CharPrevW", 2, 0, P0 | P1, 0, NULL},
    {"CharPrevExA", 4, 0, P1 | P2, 0, NULL},
    {"CharToOemA", 2, 0, P0 | P1, 0, NULL},
    {"CharToOemW", 2, 0, P0 | P1, 0, NULL},
    {"GetUserDefaultUILanguage", 0, 0, 0, 0, NULL},
    {"GetSystemDefaultUILanguage", 0, 0, 0, 0, NULL},
    {"GetUserDefaultLangID", 0, 0, 0, 0, NULL},
    {"GetSystemDefaultLangID", 0, 0, 0, 0, NULL},
    {"GetDateFormatA", 6, 0, P2 | P3 | P4, 0, NULL},
    {"GetTimeFormatA", 6, 0, P2 | P3 | P4, 0, NULL},
    {"FindFirstChangeNotificationA", 3, 0, P0, 0, NULL},
    {"FindFirstChangeNotificationW", 3, 0, P0, 0, NULL},
    {"FindCloseChangeNotification", 1, 0, 0, P0, NULL},
    {"EnumResourceLanguagesA", 5, 0, P0 | P1 | P2 | P3, 0, NULL},
    {"FatalAppExitA", 2, 0, P1, 0, NULL},
    {"OleInitialize", 1, 0, P0, 0, NULL},
    {"SysAllocString", 1, 0, P0, 0, NULL},
    {"SysAllocStringLen", 2, 0, P0, 0, NULL},
    {"SysStringLen", 1, 0, P0, 0, NULL},
    {"SysFreeString", 1, 0, P0, 0, NULL},
    {"VariantInit", 1, 0, P0, 0, NULL},
    {"VariantClear", 1, 0, P0, 0, NULL},
    {"VariantCopy", 2, 0, P0 | P1, 0, NULL},
    {"CLSIDFromString", 2, 0, P0 | P1, 0, NULL},
    {"CoCreateInstance", 5, 0, 0, 0, w64_co_create_instance},
    {"WSAAsyncSelect", 4, 0, 0, P0, NULL},
    {"WSAAsyncGetHostByName", 5, 0, P2 | P3, P0, NULL},
    {"WSACancelAsyncRequest", 1, 0, 0, 0, NULL},
    {"PlaySoundW", 3, 0, P0, 0, NULL},
    {"timeSetEvent", 5, 0, P2, 0, NULL},
    {"timeKillEvent", 1, 0, 0, 0, NULL},
    {"timeBeginPeriod", 1, 0, 0, 0, NULL},
    {"timeEndPeriod", 1, 0, 0, 0, NULL},
    {"timeGetDevCaps", 2, 0, P0, 0, NULL},
    {"waveOutGetNumDevs", 0, 0, 0, 0, NULL},
    {"waveInGetNumDevs", 0, 0, 0, 0, NULL},
    {"waveOutGetDevCapsA", 3, 0, P1, 0, NULL},
    {"waveOutGetDevCapsW", 3, 0, P1, 0, NULL},
    {"waveInGetDevCapsA", 3, 0, P1, 0, NULL},
    {"waveOutOpen", 6, 0, 0, 0, w64_wave_out_open},
    {"waveOutClose", 1, 0, 0, 0, NULL},
    {"waveOutPrepareHeader", 3, 0, P1, 0, NULL},
    {"waveOutUnprepareHeader", 3, 0, P1, 0, NULL},
    {"waveOutWrite", 3, 0, P1, 0, NULL},
    {"waveOutPause", 1, 0, 0, 0, NULL},
    {"waveOutRestart", 1, 0, 0, 0, NULL},
    {"waveOutReset", 1, 0, 0, 0, NULL},
    {"waveOutGetPosition", 3, 0, P1, 0, NULL},
    {"waveOutSetVolume", 2, 0, 0, 0, NULL},
    {"waveOutGetVolume", 2, 0, P1, 0, NULL},
    {"waveOutMessage", 4, 0, 0, 0, NULL},
    {"waveInMessage", 4, 0, 0, 0, NULL},
    {"midiInGetNumDevs", 0, 0, 0, 0, NULL},
    {"midiOutGetNumDevs", 0, 0, 0, 0, NULL},
    {"midiInGetDevCapsW", 3, 0, P1, 0, NULL},
    {"midiOutGetDevCapsW", 3, 0, P1, 0, NULL},
    {"midiInOpen", 5, 0, P0, 0, NULL},
    {"midiInClose", 1, 0, 0, 0, NULL},
    {"midiInAddBuffer", 3, 0, P1, 0, NULL},
    {"midiInPrepareHeader", 3, 0, P1, 0, NULL},
    {"midiInUnprepareHeader", 3, 0, P1, 0, NULL},
    {"midiInReset", 1, 0, 0, 0, NULL},
    {"midiInStart", 1, 0, 0, 0, NULL},
    {"midiOutOpen", 5, 0, P0, 0, NULL},
    {"midiOutClose", 1, 0, 0, 0, NULL},
    {"midiOutLongMsg", 3, 0, P1, 0, NULL},
    {"midiOutShortMsg", 2, 0, 0, 0, NULL},
    {"midiOutPrepareHeader", 3, 0, P1, 0, NULL},
    {"midiOutUnprepareHeader", 3, 0, P1, 0, NULL},
    {"midiOutReset", 1, 0, 0, 0, NULL},
    {"SetThreadDescription", 2, 0, P1, P0, NULL},
    {"GetThreadDescription", 2, 0, 0, 0, w64_get_thread_desc},
    {"IsProcessInJob", 3, 0, P2, P0, NULL},
    {"AreFileApisANSI", 0, 0, 0, 0, NULL},
    {"acmStreamOpen", 8, 0, P0 | P2 | P3 | P4, 0, NULL},
    {"InternetOpenA", 5, 0, P0 | P2 | P3, 0, NULL},
    {"InternetConnectA", 8, 0, P1 | P3 | P4, 0, NULL},
    {"HttpOpenRequestA", 8, 0, P1 | P2 | P3 | P4 | P5, 0, NULL},
    {"HttpSendRequestA", 5, 0, P1 | P3, 0, NULL},
    {"HttpQueryInfoA", 5, 0, P2 | P3 | P4, 0, NULL},
    {"InternetReadFileExA", 4, 0, P1, 0, NULL},
    {"InternetSetOptionA", 4, 0, P2, 0, NULL},
    {"InternetSetStatusCallback", 2, 0, P1, 0, NULL},
    {"InternetCrackUrlA", 4, 0, P0 | P3, 0, NULL},
    {"InternetCloseHandle", 1, 0, 0, 0, NULL},
    {"SetupDiGetClassDevsW", 4, 0, P0 | P1, P2, NULL},
    {"SetupDiEnumDeviceInterfaces", 5, 0, P1 | P2 | P4, 0, NULL},
    {"SetupDiGetDeviceInterfaceDetailW", 6, 0, P1 | P2 | P4 | P5, 0, NULL},
    {"SetupDiOpenDevRegKey", 6, 0, P1, 0, NULL},
    {"CallNtPowerInformation", 5, 0, P1 | P3, 0, NULL},
    {"CryptAcquireContextA", 5, 0, 0, 0, w64_crypt_acquire},
    {"CryptAcquireContextW", 5, 0, 0, 0, w64_crypt_acquire},
    {"CryptReleaseContext", 2, 0, 0, 0, NULL},
    {"CryptCreateHash", 5, 0, P4, 0, NULL},
    {"CryptDestroyHash", 1, 0, 0, 0, NULL},
    {"CryptDestroyKey", 1, 0, 0, 0, NULL},
    {"CryptHashData", 4, 0, P1, 0, NULL},
    {"CryptImportKey", 6, 0, P1 | P5, 0, NULL},
    {"SHChangeNotify", 4, 0, P2 | P3, 0, NULL},
    {"DdeConnect", 4, 0, P3, 0, NULL},
    {"Direct3DCreate9", 1, 0, 0, 0, NULL},
    {"GetFileVersionInfoSizeA", 2, 0, P0 | P1, 0, NULL},
    {"GetFileVersionInfoSizeW", 2, 0, P0 | P1, 0, NULL},
    {"GetFileVersionInfoSizeExW", 3, 0, P1 | P2, 0, NULL},
    {"GetFileVersionInfoA", 4, 0, P0 | P3, 0, NULL},
    {"GetFileVersionInfoW", 4, 0, P0 | P3, 0, NULL},
    {"GetFileVersionInfoExW", 5, 0, P1 | P4, 0, NULL},
    {"VerQueryValueA", 4, 0, 0, 0, w64_ver_query_value},
    {"VerQueryValueW", 4, 0, 0, 0, w64_ver_query_value},
    {"D3DKMTCloseAdapter", 1, 0, P0, 0, NULL},
    {"D3DKMTCreateDCFromMemory", 1, 0, P0, 0, NULL},
    {"D3DKMTCreateDevice", 1, 0, P0, 0, NULL},
    {"D3DKMTCreateKeyedMutex2", 1, 0, P0, 0, NULL},
    {"D3DKMTDestroyAllocation", 1, 0, P0, 0, NULL},
    {"D3DKMTDestroyDCFromMemory", 1, 0, P0, 0, NULL},
    {"D3DKMTDestroyDevice", 1, 0, P0, 0, NULL},
    {"D3DKMTDestroyKeyedMutex", 1, 0, P0, 0, NULL},
    {"D3DKMTDestroySynchronizationObject", 1, 0, P0, 0, NULL},
    {"D3DKMTEscape", 1, 0, P0, 0, NULL},
    {"D3DKMTOpenAdapterFromLuid", 1, 0, P0, 0, NULL},
    {"D3DKMTOpenKeyedMutex", 1, 0, P0, 0, NULL},
    {"D3DKMTOpenResource2", 1, 0, P0, 0, NULL},
    {"D3DKMTOpenResourceFromNtHandle", 1, 0, P0, 0, NULL},
    {"D3DKMTOpenSyncObjectFromNtHandle", 1, 0, P0, 0, NULL},
    {"D3DKMTOpenSynchronizationObject", 1, 0, P0, 0, NULL},
    {"D3DKMTQueryResourceInfo", 1, 0, P0, 0, NULL},
    {"D3DKMTQueryResourceInfoFromNtHandle", 1, 0, P0, 0, NULL},
    {"D3DKMTShareObjects", 5, 0, P0 | P1 | P4, 0, NULL},

    /* petragpu.dll (__cdecl on x86, uint64_t return in EDX:EAX) */
    {"PetraGpuGetInfo", 0, 1, 0, 0, w64_gpu_ptr_u64},
    {"PetraGpuQueryMem", 0, 1, 0, 0, w64_gpu_ptr_u64},
    {"PetraGpuGetHwInfo", 0, 1, 0, 0, w64_gpu_ptr_u64},
    {"PetraGpuCreateVmContext", 0, 1, 0, 0, w64_gpu_u64_1},
    {"PetraGpuDestroyContext", 0, 1, 0, 0, w64_gpu_u64_1},
    {"PetraGpuAllocVramEx", 0, 1, 0, 0, w64_gpu_alloc_vram_ex},
    {"PetraGpuFreeVram", 0, 1, 0, 0, w64_gpu_u64_2},
    {"PetraGpuMapVram", 0, 1, 0, 0, w64_gpu_map_vram},
    {"PetraGpuUnmapVram", 0, 1, 0, 0, w64_gpu_unmap_vram},
    {"PetraGpuVmMapVram", 0, 1, 0, 0, w64_gpu_u64_5},
    {"PetraGpuVmMapUser", 0, 1, 0, 0, w64_gpu_vm_map_user},
    {"PetraGpuVmUnmap", 0, 1, 0, 0, w64_gpu_u64_3},
    {"PetraGpuSubmitCs", 0, 1, 0, 0, w64_gpu_submit_cs},
    {"PetraGpuWaitFence", 0, 1, 0, 0, w64_gpu_u64_2},
    {"PetraGpuWaitFenceEx", 0, 1, 0, 0, w64_gpu_u64_3},
    {"PetraGpuMapFence", 0, 1, 0, 0, w64_gpu_u64_ptr},
    {"PetraGpuQueryFault", 0, 1, 0, 0, w64_gpu_query_fault},
    {"PetraGpuPresentWindow", 0, 1, 0, 0, w64_gpu_u64_ptr},

    /* petranv.dll (__cdecl on x86, uint64_t return in EDX:EAX) */
    {"PetraNvGetInfo", 0, 1, 0, 0, w64_nv_ptr_1},
    {"PetraNvQueryMem", 0, 1, 0, 0, w64_nv_ptr_1},
    {"PetraNvCreateContext", 0, 1, 0, 0, w64_gpu_u64_ptr},
    {"PetraNvDestroyContext", 0, 1, 0, 0, w64_gpu_u64_1},
    {"PetraNvAllocVram", 0, 1, 0, 0, w64_gpu_alloc_vram_ex},
    {"PetraNvFreeVram", 0, 1, 0, 0, w64_gpu_u64_2},
    {"PetraNvMapVram", 0, 1, 0, 0, w64_gpu_map_vram},
    {"PetraNvUnmapVram", 0, 1, 0, 0, w64_gpu_unmap_vram},
    {"PetraNvVmMapVram", 0, 1, 0, 0, w64_nv_u64_6},
    {"PetraNvVmMapUser", 0, 1, 0, 0, w64_gpu_vm_map_user},
    {"PetraNvVmUnmap", 0, 1, 0, 0, w64_gpu_u64_3},
    {"PetraNvCreateChannel", 0, 1, 0, 0, w64_nv_u64_2_ptr},
    {"PetraNvDestroyChannel", 0, 1, 0, 0, w64_gpu_u64_2},
    {"PetraNvSubmitPush", 0, 1, 0, 0, w64_gpu_submit_cs},
    {"PetraNvWaitFence", 0, 1, 0, 0, w64_nv_u64_4},
    {"PetraNvMapFence", 0, 1, 0, 0, w64_nv_u64_2_ptr},
    {"PetraNvQueryFault", 0, 1, 0, 0, w64_gpu_query_fault},
    {"PetraNvPresentWindow", 0, 1, 0, 0, w64_gpu_u64_ptr},

    /* opengl32 (exact x86 __stdcall dword counts; glDepthRange takes 2 doubles = 4 dwords) */
    {"wglCreateContext", 1, 0, 0, 0, NULL},
    {"wglDeleteContext", 1, 0, 0, 0, NULL},
    {"wglMakeCurrent", 2, 0, 0, 0, NULL},
    {"wglGetCurrentContext", 0, 0, 0, 0, NULL},
    {"wglGetCurrentDC", 0, 0, 0, 0, NULL},
    {"wglGetProcAddress", 1, 0, P0, 0, NULL},
    {"wglSwapLayerBuffers", 2, 0, 0, 0, NULL},
    {"glGetError", 0, 0, 0, 0, NULL},
    {"glLoadIdentity", 0, 0, 0, 0, NULL},
    {"glFinish", 0, 0, 0, 0, NULL},
    {"glLineWidth", 1, 0, 0, 0, NULL},
    {"glDepthFunc", 1, 0, 0, 0, NULL},
    {"glPointSize", 1, 0, 0, 0, NULL},
    {"glLoadMatrixf", 1, 0, P0, 0, NULL},
    {"glColor4fv", 1, 0, P0, 0, NULL},
    {"glDepthMask", 1, 0, 0, 0, NULL},
    {"glEnableClientState", 1, 0, 0, 0, NULL},
    {"glDisableClientState", 1, 0, 0, 0, NULL},
    {"glMatrixMode", 1, 0, 0, 0, NULL},
    {"glCullFace", 1, 0, 0, 0, NULL},
    {"glClear", 1, 0, 0, 0, NULL},
    {"glGetString", 1, 0, 0, 0, NULL},
    {"glEnable", 1, 0, 0, 0, NULL},
    {"glDisable", 1, 0, 0, 0, NULL},
    {"glHint", 2, 0, 0, 0, NULL},
    {"glAlphaFunc", 2, 0, 0, 0, NULL},
    {"glFogi", 2, 0, 0, 0, NULL},
    {"glFogf", 2, 0, 0, 0, NULL},
    {"glFogfv", 2, 0, P1, 0, NULL},
    {"glLightModelfv", 2, 0, P1, 0, NULL},
    {"glLightModeli", 2, 0, 0, 0, NULL},
    {"glColorMaterial", 2, 0, 0, 0, NULL},
    {"glPixelStorei", 2, 0, 0, 0, NULL},
    {"glClipPlane", 2, 0, P1, 0, NULL},
    {"glPolygonMode", 2, 0, 0, 0, NULL},
    {"glPolygonOffset", 2, 0, 0, 0, NULL},
    {"glBlendFunc", 2, 0, 0, 0, NULL},
    {"glBindTexture", 2, 0, 0, 0, NULL},
    {"glDeleteTextures", 2, 0, P1, 0, NULL},
    {"glGenTextures", 2, 0, P1, 0, NULL},
    {"glGetIntegerv", 2, 0, P1, 0, NULL},
    {"glGetFloatv", 2, 0, P1, 0, NULL},
    {"glDrawArrays", 3, 0, 0, 0, NULL},
    {"glTexEnvfv", 3, 0, P2, 0, NULL},
    {"glTexEnviv", 3, 0, P2, 0, NULL},
    {"glTexEnvi", 3, 0, 0, 0, NULL},
    {"glTexEnvf", 3, 0, 0, 0, NULL},
    {"glTexGeni", 3, 0, 0, 0, NULL},
    {"glTexGenfv", 3, 0, P2, 0, NULL},
    {"glMaterialfv", 3, 0, P2, 0, NULL},
    {"glMaterialf", 3, 0, 0, 0, NULL},
    {"glLightfv", 3, 0, P2, 0, NULL},
    {"glLightf", 3, 0, 0, 0, NULL},
    {"glNormalPointer", 3, 0, P2, 0, NULL},
    {"glTexParameteri", 3, 0, 0, 0, NULL},
    {"glDrawElements", 4, 0, P3, 0, NULL},
    {"glViewport", 4, 0, 0, 0, NULL},
    {"glDepthRange", 4, 0, 0, 0, NULL},
    {"glScissor", 4, 0, 0, 0, NULL},
    {"glVertexPointer", 4, 0, P3, 0, NULL},
    {"glColorPointer", 4, 0, P3, 0, NULL},
    {"glTexCoordPointer", 4, 0, P3, 0, NULL},
    {"glColorMask", 4, 0, 0, 0, NULL},
    {"glClearColor", 4, 0, 0, 0, NULL},
    {"glReadPixels", 7, 0, P6, 0, NULL},
    {"glCopyTexImage2D", 8, 0, 0, 0, NULL},
    {"glCopyTexSubImage2D", 8, 0, 0, 0, NULL},
    {"glTexImage2D", 9, 0, P8, 0, NULL},
    {"glTexSubImage2D", 9, 0, P8, 0, NULL},

    /* Atoms, Cube World / msvcr110 / XAudio2_8 / dinput8 / glu32 */
    {"AddAtomA", 1, 0, P0, 0, NULL},
    {"AddAtomW", 1, 0, P0, 0, NULL},
    {"FindAtomA", 1, 0, P0, 0, NULL},
    {"FindAtomW", 1, 0, P0, 0, NULL},
    {"DeleteAtom", 1, 0, 0, 0, NULL},
    {"GetAtomNameA", 3, 0, P1, 0, NULL},
    {"GetAtomNameW", 3, 0, P1, 0, NULL},
    {"GlobalAddAtomA", 1, 0, P0, 0, NULL},
    {"GlobalAddAtomW", 1, 0, P0, 0, NULL},
    {"GlobalFindAtomA", 1, 0, P0, 0, NULL},
    {"GlobalFindAtomW", 1, 0, P0, 0, NULL},
    {"GlobalDeleteAtom", 1, 0, 0, 0, NULL},
    {"GlobalGetAtomNameA", 3, 0, P1, 0, NULL},
    {"GlobalGetAtomNameW", 3, 0, P1, 0, NULL},
    {"DirectInput8Create", 5, 0, P2 | P3 | P4, 0, NULL},
    {"_PetraDiQI", 3, 0, P0 | P1 | P2, 0, NULL},
    {"_PetraDiAddRef", 1, 0, P0, 0, NULL},
    {"_PetraDiRelease", 1, 0, P0, 0, NULL},
    {"_PetraDiCreateDev", 4, 0, P0 | P1 | P2 | P3, 0, NULL},
    {"_PetraDiGetCaps", 2, 0, P0 | P1, 0, NULL},
    {"_PetraDiGetState", 3, 0, P0 | P2, 0, NULL},
    {"_PetraDiGetData", 5, 0, P0 | P2 | P3, 0, NULL},
    {"_PetraDiOk1", 1, 0, P0, 0, NULL},
    {"_PetraDiOk2", 2, 0, P0, 0, NULL},
    {"_PetraDiOk3", 3, 0, P0, 0, NULL},
    {"_PetraDiOk4", 4, 0, P0, 0, NULL},
    {"_PetraDiOk5", 5, 0, P0, 0, NULL},
    {"_PetraDiOk6", 6, 0, P0, 0, NULL},
    {"_PetraDiNoEffect", 5, 0, P0 | P3, 0, NULL},
    {"_PetraXaQI", 3, 0, P0 | P1 | P2, 0, NULL},
    {"_PetraXaAddRef", 1, 0, P0, 0, NULL},
    {"_PetraXaRelease", 1, 0, P0, 0, NULL},
    {"_PetraXaGetDevCnt", 2, 0, P0 | P1, 0, NULL},
    {"_PetraXaGetDevDet", 3, 0, P0 | P2, 0, NULL},
    {"_PetraXaInit", 3, 0, P0, 0, NULL},
    {"_PetraXaCreateSrc", 8, 0, P0 | P1 | P2 | P5 | P6 | P7, 0, NULL},
    {"_PetraXaCreateSub", 8, 0, P0 | P1 | P6 | P7, 0, NULL},
    {"_PetraXaCreateMst", 7, 0, P0 | P1 | P6, 0, NULL},
    {"_PetraXaGetPerf", 2, 0, P0 | P1, 0, NULL},
    {"_PetraXaGetVDet", 2, 0, P0 | P1, 0, NULL},
    {"_PetraXaSetVol", 3, 0, P0, 0, NULL},
    {"_PetraXaGetVol", 2, 0, P0 | P1, 0, NULL},
    {"_PetraXaDestroyV", 1, 0, P0, 0, NULL},
    {"_PetraXaStart", 3, 0, P0, 0, NULL},
    {"_PetraXaStop", 3, 0, P0, 0, NULL},
    {"_PetraXaSubmit", 3, 0, P0 | P1 | P2, 0, NULL},
    {"_PetraXaFlush", 1, 0, P0, 0, NULL},
    {"_PetraXaGetState", 2, 0, P0 | P1, 0, NULL},
    {"_PetraXaSetFreq", 3, 0, P0, 0, NULL},
    {"_PetraXaGetFreq", 2, 0, P0 | P1, 0, NULL},
    {"_PetraXaOk1", 1, 0, P0, 0, NULL},
    {"_PetraXaOk2", 2, 0, P0, 0, NULL},
    {"_PetraXaOk3", 3, 0, P0, 0, NULL},
    {"_PetraXaOk4", 4, 0, P0, 0, NULL},
    {"_PetraXaOk5", 5, 0, P0, 0, NULL},
    {"_PetraXaOk6", 6, 0, P0, 0, NULL},
    {"GetAdaptersInfo", 2, 0, P0 | P1, 0, NULL},
    {"GetDiskFreeSpaceW", 5, 0, P0 | P1 | P2 | P3 | P4, 0, NULL},
    {"CommandLineToArgvW", 2, 0, P0 | P1, 0, NULL},
    {"CreateHardLinkW", 3, 0, P0 | P1 | P2, 0, NULL},
    {"SetLocalTime", 1, 0, P0, 0, NULL},
    {"HeapWalk", 2, 0, P1, 0, NULL},
    {"GetNumaHighestNodeNumber", 1, 0, P0, 0, NULL},
    {"EnumSystemLocalesW", 2, 0, P0, 0, NULL},
    {"CreateTimerQueue", 0, 0, 0, 0, NULL},
    {"GetDateFormatW", 6, 0, P2 | P3 | P4, 0, NULL},
    {"GetTimeFormatW", 6, 0, P2 | P3 | P4, 0, NULL},
    {"PropVariantClear", 1, 0, P0, 0, NULL},
    {"EventRegister", 4, 0, P0 | P1 | P2 | P3, 0, NULL},
    {"EventWrite", 5, 0, P2 | P4, 0, NULL}, /* REGHANDLE = 2 dwords */
    {"EventUnregister", 2, 0, 0, 0, NULL},  /* REGHANDLE = 2 dwords */
    {"RegisterTraceGuidsW", 8, 0, P0 | P1 | P2 | P4 | P5 | P6 | P7, 0, NULL},
    {"UnregisterTraceGuids", 2, 0, 0, 0, NULL},  /* TRACEHANDLE = 2 dwords */
    {"GetTraceLoggerHandle", 1, 1, P0, 0, NULL}, /* returns TRACEHANDLE (u64) */
    {"TraceEvent", 3, 0, P2, 0, NULL},           /* TRACEHANDLE + ptr */
    {"GetTraceEnableFlags", 2, 0, 0, 0, NULL},   /* TRACEHANDLE = 2 dwords */
    {"GetTraceEnableLevel", 2, 0, 0, 0, NULL},   /* TRACEHANDLE = 2 dwords */
    {"GetLogicalProcessorInformation", 2, 0, P0 | P1, 0, NULL},
    {"GetLogicalProcessorInformationEx", 3, 0, P1 | P2, 0, NULL},
    {"GetProcessGroupAffinity", 3, 0, P1 | P2, P0, NULL},
    {"GetThreadGroupAffinity", 2, 0, P1, P0, NULL},
    {"SetThreadGroupAffinity", 3, 0, P1 | P2, P0, NULL},
    {"GetCurrentProcessorNumberEx", 1, 0, P0, 0, NULL},
    {"GetNumaNodeProcessorMask", 2, 0, P1, 0, NULL},
    {"CreateThreadpoolTimer", 3, 0, P0 | P1 | P2, 0, NULL},
    {"SetThreadpoolTimer", 4, 0, P1, 0, NULL},
    {"WaitForThreadpoolTimerCallbacks", 2, 0, 0, 0, NULL},
    {"CloseThreadpoolTimer", 1, 0, 0, 0, NULL},
    {"CreateThreadpoolWait", 3, 0, P0 | P1 | P2, 0, NULL},
    {"SetThreadpoolWait", 3, 0, P2, 0, NULL},
    {"CloseThreadpoolWait", 1, 0, 0, 0, NULL},
    {"FreeLibraryWhenCallbackReturns", 2, 0, P0, 0, NULL},
    {"GetDateFormatEx", 7, 0, P0 | P2 | P3 | P4 | P6, 0, NULL},
    {"GetTimeFormatEx", 6, 0, P0 | P2 | P3 | P4, 0, NULL},
    {"SetThreadStackGuarantee", 1, 0, P0, 0, NULL},
    {"CreateSymbolicLinkW", 3, 0, P0 | P1, 0, NULL},
    {"LocateXStateFeature", 3, 0, P0 | P2, 0, NULL},
    {"RoInitialize", 1, 0, 0, 0, NULL},
    {"RoUninitialize", 0, 0, 0, 0, NULL},
    {"AvSetMmThreadCharacteristicsA", 2, 0, P0 | P1, 0, NULL},
    {"AvSetMmThreadPriority", 2, 0, 0, 0, NULL},
    {"AvRevertMmThreadCharacteristics", 1, 0, 0, 0, NULL},
    {"DevGetObjectProperties", 7, 0, P1 | P4 | P5 | P6, 0, NULL},
    {"DevFreeObjectProperties", 2, 0, P1, 0, NULL},
    {"CertVerifyTimeValidity", 2, 0, 0, 0, w64_cert_verify_time_validity},
    {"PathMatchSpecW", 2, 0, P0 | P1, 0, NULL},
    {"GetNamedPipeClientProcessId", 2, 0, P1, P0, NULL},
    {"GetNamedPipeServerProcessId", 2, 0, P1, P0, NULL},
    {"CreateWellKnownSid", 4, 0, P1 | P2 | P3, 0, NULL},
    {"PrivilegeCheck", 3, 0, P1 | P2, P0, NULL},
    {"ImpersonateNamedPipeClient", 1, 0, 0, P0, NULL},
    {"AuthzAccessCheck", 9, 0, P2 | P4 | P5 | P7 | P8, 0, NULL},
    {"GetPrivateProfileStringW", 6, 0, P0 | P1 | P2 | P3 | P5, 0, NULL},
    {"GetPrivateProfileIntW", 4, 0, P0 | P1 | P3, 0, NULL},
    {"WritePrivateProfileStringW", 4, 0, P0 | P1 | P2 | P3, 0, NULL},
    {"GetOverlappedResult", 4, 0, 0, 0, w64_get_overlapped_result},
    {"CancelIo", 1, 0, 0, P0, NULL},
    {"CancelIoEx", 2, 0, P1, P0, NULL},
    {"SetProcessMitigationPolicy", 3, 0, P1, 0, NULL},
    {"CryptProtectData", 7, 0, 0, 0, w64_crypt_protect_data},
    {"CryptUnprotectData", 7, 0, 0, 0, w64_crypt_unprotect_data},
    {"CryptProtectMemory", 3, 0, P0, 0, NULL},
    {"CryptUnprotectMemory", 3, 0, P0, 0, NULL},
};

/* Qualified DLL!#ordinal descriptors for stub ordinals whose handler is shared
   and cannot be inferred from a unique non-stub function pointer. */
static const W64Desc k_w64_qual_descs[] = {
    {"comctl32.dll!#17", 0, 0, 0, 0, NULL},                      /* InitCommonControls */
    {"comctl32.dll!#381", 5, 0, P1 | P4, 0, NULL},               /* LoadIconWithScaleDown */
    {"d3d12.dll!#101", 4, 0, P0 | P2 | P3, 0, NULL},             /* D3D12CreateDevice */
    {"d3d12.dll!#102", 2, 0, P0 | P1, 0, NULL},                  /* D3D12GetDebugInterface */
    {"mmdevapi.dll!#17", 5, 0, P0 | P1 | P2 | P3 | P4, 0, NULL}, /* ActivateAudioInterfaceAsync */
    {"msi.dll!#88", 2, 0, P0 | P1, 0, NULL},                     /* MsiInstallProductW */
    {"msi.dll!#92", 3, 0, P0 | P1 | P2, 0, NULL},                /* MsiOpenDatabaseW */
    {"msi.dll!#118", 4, 0, P2 | P3, 0, NULL},                    /* MsiRecordGetStringW */
    {"msi.dll!#137", 3, 0, P0 | P2, 0, NULL},                    /* MsiSetExternalUIW */
    {"msi.dll!#141", 2, 0, P1, 0, NULL},                         /* MsiSetInternalUI */
    {"msi.dll!#159", 2, 0, 0, 0, NULL},                          /* MsiViewExecute */
    {"msi.dll!#160", 2, 0, P1, 0, NULL},                         /* MsiViewFetch */
    {"oleaut32.dll!#12", 4, 0, P0 | P1, 0, NULL},                /* VariantChangeType */
    {"oleaut32.dll!#16", 1, 0, P0, 0, NULL},                     /* SafeArrayDestroy */
    {"oleaut32.dll!#17", 1, 0, P0, 0, NULL},                     /* SafeArrayGetDim */
    {"oleaut32.dll!#19", 3, 0, P0 | P2, 0, NULL},                /* SafeArrayGetUBound */
    {"oleaut32.dll!#20", 3, 0, P0 | P2, 0, NULL},                /* SafeArrayGetLBound */
    {"oleaut32.dll!#23", 2, 0, P0 | P1, 0, NULL},                /* SafeArrayAccessData */
    {"oleaut32.dll!#24", 1, 0, P0, 0, NULL},                     /* SafeArrayUnaccessData */
    {"oleaut32.dll!#25", 3, 0, P0 | P1 | P2, 0, NULL},           /* SafeArrayGetElement */
    {"oleaut32.dll!#26", 3, 0, P0 | P1 | P2, 0, NULL},           /* SafeArrayPutElement */
    {"oleaut32.dll!#77", 2, 0, P0 | P1, 0, NULL},                /* SafeArrayGetVartype */
    {"oleaut32.dll!#162", 5, 0, P0 | P4, 0, NULL},               /* LoadRegTypeLib */
    {"oleaut32.dll!#184", 2, 0, P0 | P1, 0, NULL},               /* SystemTimeToVariantTime */
    {"oleaut32.dll!#185", 3, 0, P2, 0, NULL},                    /* VariantTimeToSystemTime */
    {"oleaut32.dll!#200", 2, 0, 0, 0, w64_get_error_info},       /* GetErrorInfo */
    {"oleaut32.dll!#201", 2, 0, P1, 0, NULL},                    /* SetErrorInfo */
    {"oleaut32.dll!#314", 4, 0, P0 | P1, 0, NULL},               /* VarBstrCmp */
    {"oleaut32.dll!#411", 3, 0, 0, 0, NULL},                     /* SafeArrayCreateVector */
    {"oleaut32.dll!#420", 3, 0, P0 | P1 | P2, 0, NULL},          /* OleCreateFontIndirect */
    {"shell32.dll!#2", 6, 0, P5, P0, NULL},                      /* SHChangeNotifyRegister */
    {"shell32.dll!#4", 1, 0, 0, 0, NULL},                        /* SHChangeNotifyDeregister */
    {"shell32.dll!#6", 6, 0, P0 | P3 | P4, 0, NULL},             /* SHDefExtractIconW */
    {"shell32.dll!#155", 1, 0, P0, 0, NULL},                     /* ILFree */
    {"shell32.dll!#190", 1, 0, P0, 0, NULL},                     /* ILCreateFromPathW */
    {"shell32.dll!#680", 0, 0, 0, 0, NULL},                      /* IsUserAnAdmin */
    {"shell32.dll!#727", 3, 0, P1 | P2, 0, NULL},                /* SHGetImageList */
    {"shlwapi.dll!#12", 2, 0, P0, 0, NULL},                      /* SHCreateMemStream */
    {"shlwapi.dll!#219", 4, 0, P0 | P1 | P2 | P3, 0, NULL},      /* QISearch */
    {"shlwapi.dll!#437", 1, 0, 0, 0, NULL},                      /* IsOS */
    {"uxtheme.dll!#47", 6, 0, P3 | P4 | P5, 0, NULL},            /* DrawThemeBackgroundEx */
    {"winspool.drv!#203", 2, 0, P0 | P1, 0, NULL},               /* GetDefaultPrinterW */
    /* wldap32.dll exports use __cdecl (LDAPAPI / BERAPI), so callee pops 0 bytes. */
    {"wldap32.dll!#22", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#26", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#27", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#30", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#32", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#33", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#35", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#41", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#45", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#46", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#50", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#60", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#79", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#143", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#200", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#211", 0, 0, 0, 0, NULL},
    {"wldap32.dll!#301", 0, 0, 0, 0, NULL},
    {"ws2_32.dll!#51", 3, 0, P0, 0, NULL},         /* gethostbyaddr */
    {"ws2_32.dll!#55", 2, 0, P0 | P1, 0, NULL},    /* getservbyname */
    {"ws2_32.dll!#56", 2, 0, P1, 0, NULL},         /* getservbyport */
    {"ws2_32.dll!#101", 4, 0, 0, P0, NULL},        /* WSAAsyncSelect */
    {"wsock32.dll!#51", 3, 0, P0, 0, NULL},        /* gethostbyaddr */
    {"wsock32.dll!#55", 2, 0, P0 | P1, 0, NULL},   /* getservbyname */
    {"wsock32.dll!#56", 2, 0, P1, 0, NULL},        /* getservbyport */
    {"wsock32.dll!#101", 4, 0, 0, P0, NULL},       /* WSAAsyncSelect */
    {"wsock32.dll!#103", 5, 0, P2 | P3, P0, NULL}, /* WSAAsyncGetHostByName */
    {"wsock32.dll!#108", 1, 0, 0, 0, NULL},        /* WSACancelAsyncRequest */
};

static const W64Desc *s_w64_cache[W64_MAX_CACHE];
static int s_w64_ready;

static void w64_cache_init(void)
{
    if (s_w64_ready) {
        return;
    }

    u32 lim = g_nsyscalls < W64_MAX_CACHE ? g_nsyscalls : W64_MAX_CACHE;
    for (u32 n = 0; n < lim; n++) {
        const char *nm = g_syscalls[n].name;
        const W64Desc *hit = NULL;

        if (nm[0] == '#') {
            char qualified[96];
            ksnprintf(qualified, sizeof qualified, "%s!%s", g_syscalls[n].dll, nm);
            for (usize i = 0; i < ARRAY_LEN(k_w64_qual_descs); i++) {
                if (!kstricmp(k_w64_qual_descs[i].name, qualified)) {
                    hit = &k_w64_qual_descs[i];
                    break;
                }
            }
        } else {
            for (usize i = 0; i < ARRAY_LEN(k_w64_descs); i++) {
                if (!kstrcmp(k_w64_descs[i].name, nm)) {
                    hit = &k_w64_descs[i];
                    break;
                }
            }
        }

        s_w64_cache[n] = hit;
    }

    /* Resolve ordinal entries (e.g. wsock32.dll!#1..#151, oleaut32.dll!#2..#150)
       by matching a unique non-stub kernel handler to its named syscall entry.
       Never alias shared generic stub handlers across unrelated ordinals. */
    for (u32 n = 0; n < lim; n++) {
        if (s_w64_cache[n] || g_syscalls[n].name[0] != '#' || g_syscalls[n].is_stub) {
            continue;
        }

        SysFn fn = g_syscalls[n].fn;
        for (u32 m = 0; m < lim; m++) {
            if (g_syscalls[m].name[0] != '#' && !g_syscalls[m].is_stub && g_syscalls[m].fn == fn &&
                s_w64_cache[m]) {
                s_w64_cache[n] = s_w64_cache[m];
                break;
            }
        }
    }
    s_w64_ready = 1;
}

u16 wow64_thunk_stack_bytes(u32 nr)
{
    w64_cache_init();

    if (nr < W64_MAX_CACHE && s_w64_cache[nr]) {
        return (u16)(s_w64_cache[nr]->stack_dwords * 4u);
    }

    return 0;
}

/* --------------------------------------------------- INT 0x80 dispatch */

static u64 w64_invoke(u32 nr, const W64Desc *d, const u32 *raw)
{
    if (d && d->custom) {
        return d->custom(raw, g_syscalls[nr].fn, g_syscalls[nr].name);
    }

    u64 a[16];
    memset(a, 0, sizeof a);

    u32 nargs = d ? (u32)d->stack_dwords : 12u;
    if (nargs > 14u) {
        nargs = 14u;
    }

    u16 pm = d ? d->ptr_mask : 0;
    u16 sm = d ? d->sext_mask : 0;
    for (u32 i = 0; i < nargs; i++) {
        if (i < 16 && (pm & (1u << i))) {
            a[i] = w64_ptr(raw[i]);
        } else if (i < 16 && (sm & (1u << i))) {
            a[i] = w64_handle(raw[i]);
        } else {
            a[i] = (u64)raw[i];
        }
    }
    return g_syscalls[nr].fn(a);
}

void wow64_syscall(TrapFrame *tf)
{
    Thread *t = g_thread;
    u32 nr = (u32)tf->rax;
    u32 esp32 = (u32)tf->rsp;
    t->user_rsp = WOW64_BASE + (u64)esp32;
    t->user_rip = WOW64_BASE + (u64)(u32)tf->rip;

    if (nr == SYS_CBRET && t->cb_ctx) {
        cb_resume(t->cb_ctx, (u32)tf->rdx);
    }

    if (nr == SYS_THREAD_ATTACH) {
        proc_tls_attach();
        tf->rax = 0;
        return;
    }

    if (nr < g_nsyscalls) {
        if (g_syscalls[nr].is_stub) {
            win32_log_stub(nr);
        }

        w64_cache_init();

        const W64Desc *d = nr < W64_MAX_CACHE ? s_w64_cache[nr] : NULL;
        if (!d) {
            kprintf("*** %s (x86): no WoW64 thunk descriptor for %s\n", g_proc_name,
                    g_syscalls[nr].name);
            w32_set_err(ERROR_CALL_NOT_IMPLEMENTED);
            tf->rax = 0;
            return;
        }

        u32 raw[16];
        memset(raw, 0, sizeof raw);

        u32 want = (u32)d->stack_dwords;
        if (d->custom && !want) {
            want = 12u;
        }

        if (want > 14u) {
            want = 14u;
        }

        /* Read 32-bit stack arguments starting at [esp32 + 4] (skipping return address). */
        if (esp32 >= (u32)(WOW64_USER_MIN - WOW64_BASE) &&
            esp32 < (u32)(WOW64_USER_MAX - WOW64_BASE) - 64u) {
            u64 arg_va = WOW64_BASE + (u64)esp32 + 4ull;
            for (u32 i = 0; i < want; i++) {
                if (!vm_user_ok(arg_va + 4ull * i, 4, 0)) {
                    break;
                }

                raw[i] = *(const u32 *)(arg_va + 4ull * i);
            }
        }

        PerfCall pc;
        pc.t0 = 0;

        if (g_perf_on) {
            perf_sys_enter(&pc, t, nr);
        }

        t->fill_len = 0;
        u64 r = w64_invoke(nr, d, raw);
        for (int i = 0; i < 8 && t->fill_len && vm_fill_pending(); i++) {
            r = w64_invoke(nr, d, raw);
        }

        if (g_proc) {
            u32 slot = g_proc->sys_trace_pos++ & (SYS_TRACE_CAP - 1);
            SysTraceEnt *se = &g_proc->sys_trace[slot];
            se->id = (u16)nr;
            se->err = (t->teb && w32_uok(t->teb + TEB_LAST_ERROR, 4, 0))
                          ? *(const u32 *)(t->teb + TEB_LAST_ERROR)
                          : 0;
            se->a0 = raw[0];
            se->a1 = raw[1];
            se->ret = r;
        }

        if (pc.t0) {
            perf_sys_leave(&pc, t, nr);
        }

        tf->rax = (u32)r;

        if (d && d->ret64) {
            tf->rdx = (u32)(r >> 32);
        }

        return;
    }

    u32 x, y;
    con_set_attr(FOREGROUND_RED | FOREGROUND_INTENSITY);
    con_get_cursor(&x, &y);

    if (x) {
        con_putc('\n');
    }

    if (nr >= SYS_UNIMPL_BASE && nr - SYS_UNIMPL_BASE < g_nunimpl) {
        const Unimpl *u = &g_unimpl[nr - SYS_UNIMPL_BASE];
        kprintf("*** %s (x86): called unimplemented API %s!%s\n", g_proc_name, u->dll, u->fn);
        proc_exit(STATUS_ENTRYPOINT_NOT_FOUND);
    }

    kprintf("*** %s (x86): invalid system call 0x%X\n", g_proc_name, nr);
    proc_exit(STATUS_INVALID_SYSTEM_SERVICE);
}

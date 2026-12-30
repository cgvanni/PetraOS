/* petra_crt0.c -- Independently written C/C++ runtime startup, initterm, atexit,
 * magic-static thread-safe init, PE static/dynamic TLS, Win32 C++11 thread/mutex/cv
 * primitives, vectorized STL algorithm helpers, and C locale helpers for PetraOS
 * programs linking PetraOS's ucrtbase.dll + vcruntime140.dll.
 *
 * Built with /O1 /GS- /Gs1048576 /Zl and linked with /nodefaultlib (ZERO Microsoft CRT!).
 */
#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;
#include <ntstatus.h>
#include <stdint.h>
#include <stddef.h>
#include <limits.h>
#include <intrin.h>
#include <xmmintrin.h>

#pragma warning(disable : 4100 4273)

int _fltused = 1;

/* Imports from PetraOS ucrtbase.dll */
typedef void(__cdecl *pvfv_t)(void);
typedef int(__cdecl *pifv_t)(void);
typedef int(__cdecl *onexit_t)(void);

extern void __cdecl _initterm(pvfv_t *first, pvfv_t *last);
extern int __cdecl _initterm_e(pifv_t *first, pifv_t *last);
extern int __cdecl _crt_atexit(pvfv_t fn);
extern void __cdecl _register_thread_local_exe_atexit_callback(PIMAGE_TLS_CALLBACK cb);
extern int __cdecl _configure_narrow_argv(int mode);
extern int __cdecl _initialize_narrow_environment(void);
extern void __cdecl _set_app_type(int app_type);
extern void __cdecl exit(int code);
extern void __cdecl _exit(int code);
extern int *__cdecl __p___argc(void);
extern char ***__cdecl __p___argv(void);
extern char ***__cdecl __p__environ(void);
extern char *__cdecl _get_narrow_winmain_command_line(void);
extern void *__cdecl malloc(size_t sz);
extern void __cdecl free(void *p);
extern int *__cdecl _errno(void);
extern const unsigned short *__cdecl __pctype_func(void);
extern int __cdecl tolower(int c);
extern int __cdecl toupper(int c);
extern long __cdecl strtol(const char *s, char **endp, int base);
extern unsigned long __cdecl strtoul(const char *s, char **endp, int base);
extern long long __cdecl strtoll(const char *s, char **endp, int base);
extern unsigned long long __cdecl strtoull(const char *s, char **endp, int base);
extern float __cdecl roundf(float x);
extern int __cdecl rand_s(unsigned int *val);

/* --------------------------------------------------- .CRT initializer sections */

#pragma section(".CRT$XIA", long, read)
#pragma section(".CRT$XIZ", long, read)
#pragma section(".CRT$XCA", long, read)
#pragma section(".CRT$XCZ", long, read)
#pragma section(".CRT$XDA", long, read)
#pragma section(".CRT$XDZ", long, read)
#pragma section(".CRT$XTA", long, read)
#pragma section(".CRT$XTZ", long, read)

__declspec(allocate(".CRT$XIA")) pifv_t __xi_a[] = {NULL};
__declspec(allocate(".CRT$XIZ")) pifv_t __xi_z[] = {NULL};
__declspec(allocate(".CRT$XCA")) pvfv_t __xc_a[] = {NULL};
__declspec(allocate(".CRT$XCZ")) pvfv_t __xc_z[] = {NULL};
__declspec(allocate(".CRT$XDA")) pvfv_t __xd_a[] = {NULL};
__declspec(allocate(".CRT$XDZ")) pvfv_t __xd_z[] = {NULL};
__declspec(allocate(".CRT$XTA")) pvfv_t __xt_a[] = {NULL};
__declspec(allocate(".CRT$XTZ")) pvfv_t __xt_z[] = {NULL};

#pragma comment(linker, "/merge:.CRT=.rdata")

static void __cdecl petra_run_xt_terminators(void) { _initterm(__xt_a, __xt_z); }

int __cdecl atexit(pvfv_t fn) { return _crt_atexit(fn); }

onexit_t __cdecl _onexit(onexit_t fn) { return _crt_atexit((pvfv_t)fn) == 0 ? fn : NULL; }

/* --------------------------------------------------- PE static & dynamic TLS (thread_local) */

#pragma section(".tls", long, read, write)
#pragma section(".tls$ZZZ", long, read, write)
#pragma section(".CRT$XLA", long, read)
#pragma section(".CRT$XLC", long, read)
#pragma section(".CRT$XLZ", long, read)

__declspec(allocate(".tls")) char _tls_start = 0;
__declspec(allocate(".tls$ZZZ")) char _tls_end = 0;

ULONG _tls_index = 0;
__declspec(thread) unsigned char __tls_guard = 0;

/* Dynamic thread_local destructor support via FLS */
typedef struct _PETRA_TLS_DTOR {
    struct _PETRA_TLS_DTOR *next;
    pvfv_t fn;
} PETRA_TLS_DTOR;

static DWORD g_tls_dtor_fls = FLS_OUT_OF_INDEXES;
static SRWLOCK g_tls_dtor_lock = SRWLOCK_INIT;

static VOID NTAPI petra_tls_dtor_fls_cb(PVOID data)
{
    PETRA_TLS_DTOR *cur = (PETRA_TLS_DTOR *)data;
    while (cur) {
        PETRA_TLS_DTOR *next = cur->next;

        if (cur->fn) {
            cur->fn();
        }

        free(cur);
        cur = next;
    }
}

int __cdecl __tlregdtor(pvfv_t fn)
{
    if (!fn) {
        return 0;
    }

    if (g_tls_dtor_fls == FLS_OUT_OF_INDEXES) {
        AcquireSRWLockExclusive(&g_tls_dtor_lock);

        if (g_tls_dtor_fls == FLS_OUT_OF_INDEXES) {
            g_tls_dtor_fls = FlsAlloc(petra_tls_dtor_fls_cb);
        }

        ReleaseSRWLockExclusive(&g_tls_dtor_lock);
    }

    if (g_tls_dtor_fls == FLS_OUT_OF_INDEXES) {
        return -1;
    }

    PETRA_TLS_DTOR *node = (PETRA_TLS_DTOR *)malloc(sizeof(PETRA_TLS_DTOR));
    if (!node) {
        return -1;
    }

    node->fn = fn;
    node->next = (PETRA_TLS_DTOR *)FlsGetValue(g_tls_dtor_fls);
    FlsSetValue(g_tls_dtor_fls, node);
    return 0;
}

void WINAPI __dyn_tls_init(PVOID hDll, DWORD reason, LPVOID reserved)
{
    if (reason != DLL_THREAD_ATTACH && reason != DLL_PROCESS_ATTACH) {
        return;
    }

    if (__tls_guard) {
        return;
    }

    __tls_guard = 1;
    _initterm(__xd_a, __xd_z);
}

void __cdecl __dyn_tls_on_demand_init(void)
{
    if (!__tls_guard) {
        __dyn_tls_init(NULL, DLL_THREAD_ATTACH, NULL);
    }
}

__declspec(allocate(".CRT$XLA")) PIMAGE_TLS_CALLBACK __xl_a = NULL;
__declspec(allocate(".CRT$XLC")) PIMAGE_TLS_CALLBACK __xl_c = __dyn_tls_init;
__declspec(allocate(".CRT$XLZ")) PIMAGE_TLS_CALLBACK __xl_z = NULL;

static VOID NTAPI petra_run_main_tls_dtors(PVOID hDll, DWORD reason, PVOID reserved)
{
    (void)hDll;
    (void)reason;
    (void)reserved;

    if (g_tls_dtor_fls != FLS_OUT_OF_INDEXES) {
        PVOID p = FlsGetValue(g_tls_dtor_fls);
        if (p) {
            FlsSetValue(g_tls_dtor_fls, NULL);
            petra_tls_dtor_fls_cb(p);
        }
    }
}

#pragma section(".rdata$T", long, read)
#ifdef _M_IX86
#pragma comment(linker, "/INCLUDE:__tls_used")

__declspec(allocate(".rdata$T"))
const IMAGE_TLS_DIRECTORY32 _tls_used = {(ULONG)(ULONG_PTR)&_tls_start,
                                         (ULONG)(ULONG_PTR)&_tls_end,
                                         (ULONG)(ULONG_PTR)&_tls_index,
                                         (ULONG)(ULONG_PTR)(&__xl_a + 1),
                                         0,
                                         0};
#else
#pragma comment(linker, "/INCLUDE:_tls_used")

__declspec(allocate(".rdata$T")) const IMAGE_TLS_DIRECTORY64 _tls_used = {(ULONGLONG)&_tls_start,
                                                                          (ULONGLONG)&_tls_end,
                                                                          (ULONGLONG)&_tls_index,
                                                                          (ULONGLONG)(&__xl_a + 1),
                                                                          0,
                                                                          0};
#endif

#define UCRT_EPOCH_DIFF_100NS 116444736000000000ULL

/* --------------------------------------------------- Thread-safe function-local statics (MSVC ABI)
 */

__declspec(thread) int _Init_thread_epoch = INT_MIN;

static SRWLOCK g_tss_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_tss_cv = CONDITION_VARIABLE_INIT;
static int g_tss_global_epoch = INT_MIN;

void __cdecl _Init_thread_header(int *pOnce)
{
    AcquireSRWLockExclusive(&g_tss_lock);
    for (;;) {
        if (*pOnce == 0) {
            *pOnce = -1;
            break;
        }

        if (*pOnce == -1) {
            SleepConditionVariableSRW(&g_tss_cv, &g_tss_lock, INFINITE, 0);
        } else {
            _Init_thread_epoch = g_tss_global_epoch;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_tss_lock);
}

void __cdecl _Init_thread_footer(int *pOnce)
{
    AcquireSRWLockExclusive(&g_tss_lock);
    g_tss_global_epoch++;
    *pOnce = g_tss_global_epoch;
    _Init_thread_epoch = g_tss_global_epoch;
    ReleaseSRWLockExclusive(&g_tss_lock);
    WakeAllConditionVariable(&g_tss_cv);
}

void __cdecl _Init_thread_abort(int *pOnce)
{
    AcquireSRWLockExclusive(&g_tss_lock);
    *pOnce = 0;
    ReleaseSRWLockExclusive(&g_tss_lock);
    WakeAllConditionVariable(&g_tss_cv);
}

/* --------------------------------------------------- Security cookie stubs */

#ifdef _M_IX86
uintptr_t __security_cookie = 0xBB40E64Eu;
#else
uintptr_t __security_cookie = 0x00002B992DDFA232ULL;
#endif

#ifdef _M_IX86
void __fastcall __security_check_cookie(uintptr_t cookie)
#else
void __cdecl __security_check_cookie(uintptr_t cookie)
#endif
{
    if (cookie != __security_cookie) {
        TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
    }
}

void __cdecl __GSHandlerCheck(void) {}
void __cdecl __report_rangecheckfailure(void)
{
    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
}

/* --------------------------------------------------- Common CRT startup helper */

void petra_crt_startup_init(int app_type)
{
    _set_app_type(app_type);
    _configure_narrow_argv(1);
    _initialize_narrow_environment();
    _crt_atexit(petra_run_xt_terminators);
    _register_thread_local_exe_atexit_callback(petra_run_main_tls_dtors);
    __dyn_tls_on_demand_init();

    int r = _initterm_e(__xi_a, __xi_z);
    if (r != 0) {
        _exit(r);
    }

    _initterm(__xc_a, __xc_z);
}

/* --------------------------------------------------- Win32 WaitOnAddress shims */

static FARPROC petra_resolve_synch_fn(const char *name)
{
    HMODULE h = GetModuleHandleA("kernel32.dll");

    FARPROC fp = h ? GetProcAddress(h, name) : NULL;
    if (!fp) {
        h = GetModuleHandleA("kernelbase.dll");
        if (h) {
            fp = GetProcAddress(h, name);
        }
    }

    return fp;
}

BOOL WINAPI WaitOnAddress(volatile VOID *Address, PVOID CompareAddress, SIZE_T AddressSize,
                          DWORD dwMilliseconds)
{
    typedef BOOL(WINAPI * pfn_woa)(volatile VOID *, PVOID, SIZE_T, DWORD);

    static pfn_woa s_woa = NULL;
    if (!s_woa) {
        s_woa = (pfn_woa)petra_resolve_synch_fn("WaitOnAddress");
    }

    if (s_woa) {
        return s_woa(Address, CompareAddress, AddressSize, dwMilliseconds);
    }

    Sleep(dwMilliseconds == 0 ? 0 : 1);
    return TRUE;
}

VOID WINAPI WakeByAddressSingle(PVOID Address)
{
    typedef VOID(WINAPI * pfn_w)(PVOID);

    static pfn_w s_w = NULL;
    if (!s_w) {
        s_w = (pfn_w)petra_resolve_synch_fn("WakeByAddressSingle");
    }

    if (s_w) {
        s_w(Address);
    }
}

VOID WINAPI WakeByAddressAll(PVOID Address)
{
    typedef VOID(WINAPI * pfn_w)(PVOID);

    static pfn_w s_w = NULL;
    if (!s_w) {
        s_w = (pfn_w)petra_resolve_synch_fn("WakeByAddressAll");
    }

    if (s_w) {
        s_w(Address);
    }
}

/* --------------------------------------------------- MSVC STL C++11 thread/mutex/cv/chrono ABI */

typedef struct {
    void *_Hnd;
    unsigned int _Id;
} petra_thrd_t;

typedef struct {
    int64_t sec;
    long nsec;
} petra_xtime_t;

typedef struct {
    int type;
    SRWLOCK srw;
    DWORD owner_tid;
    int count;
} petra_mtx_imp_t;

typedef struct {
    CONDITION_VARIABLE cv;
} petra_cnd_imp_t;

int __cdecl _Thrd_join(petra_thrd_t thr, int *code)
{
    if (!thr._Hnd) {
        return 1;
    }

    if (WaitForSingleObject((HANDLE)thr._Hnd, INFINITE) != WAIT_OBJECT_0) {
        return 4;
    }

    DWORD ec = 0;

    if (code) {
        GetExitCodeThread((HANDLE)thr._Hnd, &ec);
        *code = (int)ec;
    }

    CloseHandle((HANDLE)thr._Hnd);
    return 0;
}

int __cdecl _Thrd_detach(petra_thrd_t thr)
{
    if (!thr._Hnd) {
        return 1;
    }

    return CloseHandle((HANDLE)thr._Hnd) ? 0 : 4;
}

unsigned int __cdecl _Thrd_id(void) { return (unsigned int)GetCurrentThreadId(); }

void __cdecl _Thrd_yield(void) { SwitchToThread(); }

unsigned int __cdecl _Thrd_hardware_concurrency(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors ? (unsigned int)si.dwNumberOfProcessors : 1u;
}

long long __cdecl _Xtime_get_ticks(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    const uint64_t EPOCH_DIFF = UCRT_EPOCH_DIFF_100NS;
    return ticks >= EPOCH_DIFF ? (long long)(ticks - EPOCH_DIFF) : 0LL;
}

long __cdecl _Xtime_diff_to_millis2(const petra_xtime_t *xt1, const petra_xtime_t *xt2)
{
    int64_t ds = xt1->sec - xt2->sec;
    int64_t dn = (int64_t)xt1->nsec - (int64_t)xt2->nsec;

    int64_t ms = ds * 1000LL + (dn + 999999LL) / 1000000LL;
    if (ms < 0) {
        return 0;
    }

    if (ms > LONG_MAX) {
        return LONG_MAX;
    }

    return (long)ms;
}

void __cdecl _Thrd_sleep(const petra_xtime_t *xt)
{
    if (!xt) {
        Sleep(0);
        return;
    }

    long long now_ticks = _Xtime_get_ticks();
    petra_xtime_t now;
    now.sec = now_ticks / 10000000LL;
    now.nsec = (long)((now_ticks % 10000000LL) * 100LL);
    long ms = _Xtime_diff_to_millis2(xt, &now);
    Sleep((DWORD)(ms > 0 ? ms : 0));
}

long long __cdecl _Query_perf_counter(void)
{
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

long long __cdecl _Query_perf_frequency(void)
{
    LARGE_INTEGER li;
    QueryPerformanceFrequency(&li);
    return li.QuadPart ? li.QuadPart : 10000000LL;
}

void __cdecl _Mtx_init_in_situ(void *mtx, int type)
{
    petra_mtx_imp_t *m = (petra_mtx_imp_t *)mtx;
    m->type = type;
    InitializeSRWLock(&m->srw);
    m->owner_tid = 0;
    m->count = 0;
}

void __cdecl _Mtx_destroy_in_situ(void *mtx) { (void)mtx; }

int __cdecl _Mtx_lock(void *mtx)
{
    petra_mtx_imp_t *m = (petra_mtx_imp_t *)mtx;

    DWORD tid = GetCurrentThreadId();
    if ((m->type & 0x100) && m->owner_tid == tid) {
        m->count++;
        return 0;
    }

    AcquireSRWLockExclusive(&m->srw);
    m->owner_tid = tid;
    m->count = 1;
    return 0;
}

int __cdecl _Mtx_trylock(void *mtx)
{
    petra_mtx_imp_t *m = (petra_mtx_imp_t *)mtx;

    DWORD tid = GetCurrentThreadId();
    if ((m->type & 0x100) && m->owner_tid == tid) {
        m->count++;
        return 0;
    }

    if (!TryAcquireSRWLockExclusive(&m->srw)) {
        return 3;
    }

    m->owner_tid = tid;
    m->count = 1;
    return 0;
}

int __cdecl _Mtx_unlock(void *mtx)
{
    petra_mtx_imp_t *m = (petra_mtx_imp_t *)mtx;
    if (--m->count > 0) {
        return 0;
    }

    m->owner_tid = 0;
    ReleaseSRWLockExclusive(&m->srw);
    return 0;
}

int __cdecl _Mtx_current_owns(void *mtx)
{
    petra_mtx_imp_t *m = (petra_mtx_imp_t *)mtx;
    return m->owner_tid == GetCurrentThreadId() && m->count > 0;
}

void __cdecl _Cnd_init_in_situ(void *cnd)
{
    petra_cnd_imp_t *c = (petra_cnd_imp_t *)cnd;
    InitializeConditionVariable(&c->cv);
}

void __cdecl _Cnd_destroy_in_situ(void *cnd) { (void)cnd; }

int __cdecl _Cnd_wait(void *cnd, void *mtx)
{
    petra_cnd_imp_t *c = (petra_cnd_imp_t *)cnd;
    petra_mtx_imp_t *m = (petra_mtx_imp_t *)mtx;
    DWORD tid = m->owner_tid;
    int cnt = m->count;
    m->owner_tid = 0;
    m->count = 0;
    BOOL ok = SleepConditionVariableSRW(&c->cv, &m->srw, INFINITE, 0);
    m->owner_tid = tid;
    m->count = cnt;
    return ok ? 0 : 4;
}

int __cdecl _Cnd_timedwait(void *cnd, void *mtx, const petra_xtime_t *xt)
{
    petra_cnd_imp_t *c = (petra_cnd_imp_t *)cnd;
    petra_mtx_imp_t *m = (petra_mtx_imp_t *)mtx;
    long long now_ticks = _Xtime_get_ticks();
    petra_xtime_t now;
    now.sec = now_ticks / 10000000LL;
    now.nsec = (long)((now_ticks % 10000000LL) * 100LL);
    long ms = xt ? _Xtime_diff_to_millis2(xt, &now) : 0;
    DWORD tid = m->owner_tid;
    int cnt = m->count;
    m->owner_tid = 0;
    m->count = 0;
    BOOL ok = SleepConditionVariableSRW(&c->cv, &m->srw, (DWORD)(ms > 0 ? ms : 0), 0);
    DWORD err = ok ? 0 : GetLastError();
    m->owner_tid = tid;
    m->count = cnt;

    if (ok) {
        return 0;
    }

    return err == ERROR_TIMEOUT ? 2 : 4;
}

int __cdecl _Cnd_signal(void *cnd)
{
    petra_cnd_imp_t *c = (petra_cnd_imp_t *)cnd;
    WakeConditionVariable(&c->cv);
    return 0;
}

int __cdecl _Cnd_broadcast(void *cnd)
{
    petra_cnd_imp_t *c = (petra_cnd_imp_t *)cnd;
    WakeAllConditionVariable(&c->cv);
    return 0;
}

void __cdecl _Cnd_do_broadcast_at_thread_exit(void) {}

/* MSVC std::call_once ABI: alias __imp___std_init_once_* directly to kernel32 InitOnce* */
#pragma comment( \
    linker, "/alternatename:__imp___std_init_once_begin_initialize=__imp_InitOnceBeginInitialize")
#pragma comment(linker, "/alternatename:__imp___std_init_once_complete=__imp_InitOnceComplete")

void __stdcall __std_init_once_link_alternate_names_and_abort(void)
{
    /* Reference InitOnceBeginInitialize/InitOnceComplete so kernel32.lib resolves their __imp_
     * slots */
    volatile void *a = (void *)InitOnceBeginInitialize;
    volatile void *b = (void *)InitOnceComplete;
    (void)a;
    (void)b;
    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
}

/* MSVC <atomic> wait/notify shims */
int __stdcall __std_atomic_wait_direct(const volatile void *addr, void *cmp, size_t sz,
                                       unsigned long timeout)
{
    return WaitOnAddress((volatile VOID *)addr, cmp, sz, timeout) ? 1 : 0;
}

void __stdcall __std_atomic_notify_one_direct(const volatile void *addr)
{
    WakeByAddressSingle((PVOID)addr);
}

void __stdcall __std_atomic_notify_all_direct(const volatile void *addr)
{
    WakeByAddressAll((PVOID)addr);
}

/* MSVC std::random_device helper */
unsigned int __cdecl _Random_device(void)
{
    unsigned int v = 0;
    rand_s(&v);
    return v;
}

#ifndef _M_IX86
/* MSVC auto-vectorized roundf x4 (XMM0 in -> XMM0 out, undecorated name __vdecl_roundf4) */
__m128 __vectorcall petra_vdecl_roundf4(__m128 v)
{
    float tmp[4];
    _mm_storeu_ps(tmp, v);
    tmp[0] = roundf(tmp[0]);
    tmp[1] = roundf(tmp[1]);
    tmp[2] = roundf(tmp[2]);
    tmp[3] = roundf(tmp[3]);
    return _mm_loadu_ps(tmp);
}
#pragma comment(linker, "/alternatename:__vdecl_roundf4=petra_vdecl_roundf4@@16")
#endif

/* --------------------------------------------------- MSVC 14.44 STL vectorized algorithm helpers
 */

void __cdecl __std_reverse_trivially_swappable_1(void *first, void *last)
{
    uint8_t *a = (uint8_t *)first, *b = (uint8_t *)last;
    while (a < b) {
        --b;
        uint8_t t = *a;
        *a = *b;
        *b = t;
        ++a;
    }
}

void __cdecl __std_reverse_trivially_swappable_2(void *first, void *last)
{
    uint16_t *a = (uint16_t *)first, *b = (uint16_t *)last;
    while (a < b) {
        --b;
        uint16_t t = *a;
        *a = *b;
        *b = t;
        ++a;
    }
}

void __cdecl __std_reverse_trivially_swappable_4(void *first, void *last)
{
    uint32_t *a = (uint32_t *)first, *b = (uint32_t *)last;
    while (a < b) {
        --b;
        uint32_t t = *a;
        *a = *b;
        *b = t;
        ++a;
    }
}

void __cdecl __std_reverse_trivially_swappable_8(void *first, void *last)
{
    uint64_t *a = (uint64_t *)first, *b = (uint64_t *)last;
    while (a < b) {
        --b;
        uint64_t t = *a;
        *a = *b;
        *b = t;
        ++a;
    }
}

void __cdecl __std_swap_ranges_trivially_swappable_noalias(void *first1, void *last1, void *first2)
{
    uint8_t *a = (uint8_t *)first1, *e = (uint8_t *)last1, *b = (uint8_t *)first2;
    while (a < e) {
        uint8_t t = *a;
        *a = *b;
        *b = t;
        ++a;
        ++b;
    }
}

size_t __stdcall __std_count_trivial_1(const void *first, const void *last, uint8_t val)
{
    size_t n = 0;
    for (const uint8_t *p = (const uint8_t *)first, *e = (const uint8_t *)last; p != e; ++p) {
        if (*p == val) {
            ++n;
        }
    }
    return n;
}

size_t __stdcall __std_count_trivial_2(const void *first, const void *last, uint16_t val)
{
    size_t n = 0;
    for (const uint16_t *p = (const uint16_t *)first, *e = (const uint16_t *)last; p != e; ++p) {
        if (*p == val) {
            ++n;
        }
    }
    return n;
}

size_t __stdcall __std_count_trivial_4(const void *first, const void *last, uint32_t val)
{
    size_t n = 0;
    for (const uint32_t *p = (const uint32_t *)first, *e = (const uint32_t *)last; p != e; ++p) {
        if (*p == val) {
            ++n;
        }
    }
    return n;
}

size_t __stdcall __std_count_trivial_8(const void *first, const void *last, uint64_t val)
{
    size_t n = 0;
    for (const uint64_t *p = (const uint64_t *)first, *e = (const uint64_t *)last; p != e; ++p) {
        if (*p == val) {
            ++n;
        }
    }
    return n;
}

const void *__stdcall __std_find_trivial_1(const void *first, const void *last, uint8_t val)
{
    for (const uint8_t *p = (const uint8_t *)first, *e = (const uint8_t *)last; p != e; ++p) {
        if (*p == val) {
            return p;
        }
    }
    return last;
}

const void *__stdcall __std_find_trivial_2(const void *first, const void *last, uint16_t val)
{
    for (const uint16_t *p = (const uint16_t *)first, *e = (const uint16_t *)last; p != e; ++p) {
        if (*p == val) {
            return p;
        }
    }
    return last;
}

const void *__stdcall __std_find_trivial_4(const void *first, const void *last, uint32_t val)
{
    for (const uint32_t *p = (const uint32_t *)first, *e = (const uint32_t *)last; p != e; ++p) {
        if (*p == val) {
            return p;
        }
    }
    return last;
}

const void *__stdcall __std_find_trivial_8(const void *first, const void *last, uint64_t val)
{
    for (const uint64_t *p = (const uint64_t *)first, *e = (const uint64_t *)last; p != e; ++p) {
        if (*p == val) {
            return p;
        }
    }
    return last;
}

const void *__stdcall __std_find_last_trivial_1(const void *first, const void *last, uint8_t val)
{
    const uint8_t *a = (const uint8_t *)first, *p = (const uint8_t *)last;
    while (p != a) {
        --p;

        if (*p == val) {
            return p;
        }
    }
    return last;
}

const void *__stdcall __std_find_last_trivial_2(const void *first, const void *last, uint16_t val)
{
    const uint16_t *a = (const uint16_t *)first, *p = (const uint16_t *)last;
    while (p != a) {
        --p;

        if (*p == val) {
            return p;
        }
    }
    return last;
}

const void *__stdcall __std_find_last_trivial_4(const void *first, const void *last, uint32_t val)
{
    const uint32_t *a = (const uint32_t *)first, *p = (const uint32_t *)last;
    while (p != a) {
        --p;

        if (*p == val) {
            return p;
        }
    }
    return last;
}

const void *__stdcall __std_find_last_trivial_8(const void *first, const void *last, uint64_t val)
{
    const uint64_t *a = (const uint64_t *)first, *p = (const uint64_t *)last;
    while (p != a) {
        --p;

        if (*p == val) {
            return p;
        }
    }
    return last;
}

const void *__stdcall __std_search_1(const void *first1, const void *last1, const void *first2,
                                     size_t count2)
{
    const uint8_t *h = (const uint8_t *)first1, *he = (const uint8_t *)last1;
    const uint8_t *n = (const uint8_t *)first2;

    if (count2 == 0) {
        return first1;
    }

    size_t hlen = (size_t)(he - h);
    if (count2 > hlen) {
        return last1;
    }

    size_t lim = hlen - count2;
    for (size_t i = 0; i <= lim; ++i) {
        size_t j = 0;
        while (j < count2 && h[i + j] == n[j]) {
            ++j;
        }

        if (j == count2) {
            return h + i;
        }
    }
    return last1;
}

const void *__stdcall __std_search_2(const void *first1, const void *last1, const void *first2,
                                     size_t count2)
{
    const uint16_t *h = (const uint16_t *)first1, *he = (const uint16_t *)last1;
    const uint16_t *n = (const uint16_t *)first2;

    if (count2 == 0) {
        return first1;
    }

    size_t hlen = (size_t)(he - h);
    if (count2 > hlen) {
        return last1;
    }

    size_t lim = hlen - count2;
    for (size_t i = 0; i <= lim; ++i) {
        size_t j = 0;
        while (j < count2 && h[i + j] == n[j]) {
            ++j;
        }

        if (j == count2) {
            return h + i;
        }
    }
    return last1;
}

const void *__stdcall __std_find_end_1(const void *first1, const void *last1, const void *first2,
                                       size_t count2)
{
    const uint8_t *h = (const uint8_t *)first1, *he = (const uint8_t *)last1;
    const uint8_t *n = (const uint8_t *)first2;

    if (count2 == 0) {
        return last1;
    }

    size_t hlen = (size_t)(he - h);
    if (count2 > hlen) {
        return last1;
    }

    for (size_t i = hlen - count2 + 1; i-- > 0;) {
        size_t j = 0;
        while (j < count2 && h[i + j] == n[j]) {
            ++j;
        }

        if (j == count2) {
            return h + i;
        }
    }
    return last1;
}

const void *__stdcall __std_find_end_2(const void *first1, const void *last1, const void *first2,
                                       size_t count2)
{
    const uint16_t *h = (const uint16_t *)first1, *he = (const uint16_t *)last1;
    const uint16_t *n = (const uint16_t *)first2;

    if (count2 == 0) {
        return last1;
    }

    size_t hlen = (size_t)(he - h);
    if (count2 > hlen) {
        return last1;
    }

    for (size_t i = hlen - count2 + 1; i-- > 0;) {
        size_t j = 0;
        while (j < count2 && h[i + j] == n[j]) {
            ++j;
        }

        if (j == count2) {
            return h + i;
        }
    }
    return last1;
}

size_t __stdcall __std_find_first_of_trivial_pos_1(const void *hay, size_t hlen, const void *ndl,
                                                   size_t nlen)
{
    const uint8_t *h = (const uint8_t *)hay, *n = (const uint8_t *)ndl;
    for (size_t i = 0; i < hlen; ++i) {
        for (size_t j = 0; j < nlen; ++j) {
            if (h[i] == n[j]) {
                return i;
            }
        }
    }
    return (size_t)-1;
}

size_t __stdcall __std_find_first_of_trivial_pos_2(const void *hay, size_t hlen, const void *ndl,
                                                   size_t nlen)
{
    const uint16_t *h = (const uint16_t *)hay, *n = (const uint16_t *)ndl;
    for (size_t i = 0; i < hlen; ++i) {
        for (size_t j = 0; j < nlen; ++j) {
            if (h[i] == n[j]) {
                return i;
            }
        }
    }
    return (size_t)-1;
}

size_t __stdcall __std_find_first_of_trivial_pos_4(const void *hay, size_t hlen, const void *ndl,
                                                   size_t nlen)
{
    const uint32_t *h = (const uint32_t *)hay, *n = (const uint32_t *)ndl;
    for (size_t i = 0; i < hlen; ++i) {
        for (size_t j = 0; j < nlen; ++j) {
            if (h[i] == n[j]) {
                return i;
            }
        }
    }
    return (size_t)-1;
}

size_t __stdcall __std_find_first_of_trivial_pos_8(const void *hay, size_t hlen, const void *ndl,
                                                   size_t nlen)
{
    const uint64_t *h = (const uint64_t *)hay, *n = (const uint64_t *)ndl;
    for (size_t i = 0; i < hlen; ++i) {
        for (size_t j = 0; j < nlen; ++j) {
            if (h[i] == n[j]) {
                return i;
            }
        }
    }
    return (size_t)-1;
}

size_t __stdcall __std_find_last_of_trivial_pos_1(const void *hay, size_t hlen, const void *ndl,
                                                  size_t nlen)
{
    const uint8_t *h = (const uint8_t *)hay, *n = (const uint8_t *)ndl;
    for (size_t i = hlen; i-- > 0;) {
        for (size_t j = 0; j < nlen; ++j) {
            if (h[i] == n[j]) {
                return i;
            }
        }
    }
    return (size_t)-1;
}

size_t __stdcall __std_find_last_of_trivial_pos_2(const void *hay, size_t hlen, const void *ndl,
                                                  size_t nlen)
{
    const uint16_t *h = (const uint16_t *)hay, *n = (const uint16_t *)ndl;
    for (size_t i = hlen; i-- > 0;) {
        for (size_t j = 0; j < nlen; ++j) {
            if (h[i] == n[j]) {
                return i;
            }
        }
    }
    return (size_t)-1;
}

#define PETRA_DEF_MINMAX_EL(SUF, ST, UT)                                               \
    const void *__stdcall __std_min_element_##SUF(const void *first, const void *last, \
                                                  unsigned char is_signed)             \
    {                                                                                  \
        if (first == last)                                                             \
            return first;                                                              \
        if (is_signed) {                                                               \
            const ST *best = (const ST *)first, *p = best + 1, *e = (const ST *)last;  \
            for (; p != e; ++p)                                                        \
                if (*p < *best)                                                        \
                    best = p;                                                          \
            return best;                                                               \
        } else {                                                                       \
            const UT *best = (const UT *)first, *p = best + 1, *e = (const UT *)last;  \
            for (; p != e; ++p)                                                        \
                if (*p < *best)                                                        \
                    best = p;                                                          \
            return best;                                                               \
        }                                                                              \
    }                                                                                  \
    const void *__stdcall __std_max_element_##SUF(const void *first, const void *last, \
                                                  unsigned char is_signed)             \
    {                                                                                  \
        if (first == last)                                                             \
            return first;                                                              \
        if (is_signed) {                                                               \
            const ST *best = (const ST *)first, *p = best + 1, *e = (const ST *)last;  \
            for (; p != e; ++p)                                                        \
                if (*best < *p)                                                        \
                    best = p;                                                          \
            return best;                                                               \
        } else {                                                                       \
            const UT *best = (const UT *)first, *p = best + 1, *e = (const UT *)last;  \
            for (; p != e; ++p)                                                        \
                if (*best < *p)                                                        \
                    best = p;                                                          \
            return best;                                                               \
        }                                                                              \
    }                                                                                  \
    ST __stdcall __std_min_##SUF##i(const void *first, const void *last)               \
    {                                                                                  \
        return *(const ST *)__std_min_element_##SUF(first, last, 1);                   \
    }                                                                                  \
    UT __stdcall __std_min_##SUF##u(const void *first, const void *last)               \
    {                                                                                  \
        return *(const UT *)__std_min_element_##SUF(first, last, 0);                   \
    }                                                                                  \
    ST __stdcall __std_max_##SUF##i(const void *first, const void *last)               \
    {                                                                                  \
        return *(const ST *)__std_max_element_##SUF(first, last, 1);                   \
    }                                                                                  \
    UT __stdcall __std_max_##SUF##u(const void *first, const void *last)               \
    {                                                                                  \
        return *(const UT *)__std_max_element_##SUF(first, last, 0);                   \
    }

PETRA_DEF_MINMAX_EL(1, int8_t, uint8_t)
PETRA_DEF_MINMAX_EL(2, int16_t, uint16_t)
PETRA_DEF_MINMAX_EL(4, int32_t, uint32_t)
PETRA_DEF_MINMAX_EL(8, int64_t, uint64_t)

const void *__stdcall __std_min_element_f(const void *first, const void *last, unsigned char unused)
{
    if (first == last) {
        return first;
    }

    const float *best = (const float *)first, *p = best + 1, *e = (const float *)last;
    for (; p != e; ++p) {
        if (*p < *best) {
            best = p;
        }
    }
    return best;
}

const void *__stdcall __std_max_element_f(const void *first, const void *last, unsigned char unused)
{
    if (first == last) {
        return first;
    }

    const float *best = (const float *)first, *p = best + 1, *e = (const float *)last;
    for (; p != e; ++p) {
        if (*best < *p) {
            best = p;
        }
    }
    return best;
}

const void *__stdcall __std_min_element_d(const void *first, const void *last, unsigned char unused)
{
    if (first == last) {
        return first;
    }

    const double *best = (const double *)first, *p = best + 1, *e = (const double *)last;
    for (; p != e; ++p) {
        if (*p < *best) {
            best = p;
        }
    }
    return best;
}

const void *__stdcall __std_max_element_d(const void *first, const void *last, unsigned char unused)
{
    if (first == last) {
        return first;
    }

    const double *best = (const double *)first, *p = best + 1, *e = (const double *)last;
    for (; p != e; ++p) {
        if (*best < *p) {
            best = p;
        }
    }
    return best;
}

float __stdcall __std_min_f(const void *first, const void *last)
{
    return *(const float *)__std_min_element_f(first, last, 0);
}
float __stdcall __std_max_f(const void *first, const void *last)
{
    return *(const float *)__std_max_element_f(first, last, 0);
}
double __stdcall __std_min_d(const void *first, const void *last)
{
    return *(const double *)__std_min_element_d(first, last, 0);
}
double __stdcall __std_max_d(const void *first, const void *last)
{
    return *(const double *)__std_max_element_d(first, last, 0);
}

size_t __stdcall __std_mismatch_1(const void *first1, const void *first2, size_t count)
{
    const uint8_t *a = (const uint8_t *)first1, *b = (const uint8_t *)first2;
    for (size_t i = 0; i < count; ++i) {
        if (a[i] != b[i]) {
            return i;
        }
    }
    return count;
}

size_t __stdcall __std_mismatch_2(const void *first1, const void *first2, size_t count)
{
    const uint16_t *a = (const uint16_t *)first1, *b = (const uint16_t *)first2;
    for (size_t i = 0; i < count; ++i) {
        if (a[i] != b[i]) {
            return i;
        }
    }
    return count;
}

size_t __stdcall __std_mismatch_4(const void *first1, const void *first2, size_t count)
{
    const uint32_t *a = (const uint32_t *)first1, *b = (const uint32_t *)first2;
    for (size_t i = 0; i < count; ++i) {
        if (a[i] != b[i]) {
            return i;
        }
    }
    return count;
}

size_t __stdcall __std_mismatch_8(const void *first1, const void *first2, size_t count)
{
    const uint64_t *a = (const uint64_t *)first1, *b = (const uint64_t *)first2;
    for (size_t i = 0; i < count; ++i) {
        if (a[i] != b[i]) {
            return i;
        }
    }
    return count;
}

/* --------------------------------------------------- MSVC STL C-locale helpers (<xlocinfo> /
 * <xlocnum>) */

typedef struct {
    unsigned int _Page;
    const short *_Table;
    int _Delfl;
    wchar_t *_LocaleName;
} petra_Ctypevec;

typedef struct {
    unsigned int _Page;
    unsigned int _Mbcurmax;
    int _Isclocale;
    unsigned char _Isleadbyte[32];
} petra_Cvtvec;

petra_Ctypevec __cdecl _Getctype(void)
{
    petra_Ctypevec v;
    v._Page = 0;
    v._Table = (const short *)__pctype_func();
    v._Delfl = 0;
    v._LocaleName = NULL;
    return v;
}

petra_Cvtvec __cdecl _Getcvt(void)
{
    petra_Cvtvec v;
    memset(&v, 0, sizeof(v));
    v._Page = 0;
    v._Mbcurmax = 1;
    v._Isclocale = 1;
    return v;
}

int __cdecl _Tolower(int ch, const petra_Ctypevec *ct)
{
    (void)ct;

    if (ch < 0) {
        return ch;
    }

    return tolower(ch & 0xFF);
}

int __cdecl _Toupper(int ch, const petra_Ctypevec *ct)
{
    (void)ct;

    if (ch < 0) {
        return ch;
    }

    return toupper(ch & 0xFF);
}

long __cdecl _Stolx(const char *s, char **endp, int base, int *perr)
{
    int *ep = _errno();
    int saved = *ep;
    *ep = 0;
    long v = strtol(s, endp, base);

    if (perr) {
        *perr = *ep;
    }

    *ep = saved;
    return v;
}

unsigned long __cdecl _Stoulx(const char *s, char **endp, int base, int *perr)
{
    int *ep = _errno();
    int saved = *ep;
    *ep = 0;
    unsigned long v = strtoul(s, endp, base);

    if (perr) {
        *perr = *ep;
    }

    *ep = saved;
    return v;
}

long long __cdecl _Stollx(const char *s, char **endp, int base, int *perr)
{
    int *ep = _errno();
    int saved = *ep;
    *ep = 0;
    long long v = strtoll(s, endp, base);

    if (perr) {
        *perr = *ep;
    }

    *ep = saved;
    return v;
}

unsigned long long __cdecl _Stoullx(const char *s, char **endp, int base, int *perr)
{
    int *ep = _errno();
    int saved = *ep;
    *ep = 0;
    unsigned long long v = strtoull(s, endp, base);

    if (perr) {
        *perr = *ep;
    }

    *ep = saved;
    return v;
}

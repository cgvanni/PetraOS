/* msvcrt.c -- PetraOS legacy MSVCRT.dll compatibility layer.
 * Compiled with /nodefaultlib, linking ONLY kernel32.lib + ucrtbase.lib + vcruntime140.lib.
 *
 * Because PetraOS's ucrtbase.dll natively uses the classic 48-byte
 * FILE layout (g_ucrt_iob), ALL FILE* streams and DATA globals are shared
 * directly with ucrtbase.dll via PE export forwarders (zero msv_fix translation!).
 *
 * This file implements only the legacy MSVCRT-specific wrappers:
 *   - __getmainargs / __wgetmainargs
 *   - legacy printf/scanf wrappers with MSVCRT option flags (0x04|0x08|0x10)
 *     and 2-arg legacy swprintf/vswprintf
 *   - _lock / _unlock, _onexit / __dllonexit / atexit, _amsg_exit, _XcptFilter
 *   - variadic _sopen / _wsopen
 *   - legacy C++ std::exception & type_info methods (with RTTI locator at vtable[-1])
 */
#include "ucrt_int.h"

/* Imports from PetraOS ucrtbase.dll */
extern UCRT_FILE *__cdecl __acrt_iob_func(unsigned int idx);
extern int __cdecl _configure_narrow_argv(int mode);
extern int __cdecl _configure_wide_argv(int mode);
extern int __cdecl _initialize_narrow_environment(void);
extern int __cdecl _initialize_wide_environment(void);
extern int *__cdecl __p___argc(void);
extern char ***__cdecl __p___argv(void);
extern wchar_t ***__cdecl __p___wargv(void);
extern char ***__cdecl __p__environ(void);
extern wchar_t ***__cdecl __p__wenviron(void);
extern int __cdecl _set_new_mode(int mode);
extern int __cdecl _initialize_onexit_table(UCRT_ONEXIT_TABLE *table);
extern int __cdecl _register_onexit_function(UCRT_ONEXIT_TABLE *table, ucrt_onexit_t fn);
extern int __cdecl _execute_onexit_table(UCRT_ONEXIT_TABLE *table);
extern int __cdecl _crt_atexit(void(__cdecl *fn)(void));
extern void __cdecl _exit(int code);
extern void *__cdecl malloc(size_t sz);
extern void *__cdecl realloc(void *p, size_t sz);
extern void __cdecl free(void *p);
extern size_t __cdecl _msize(void *p);
extern size_t __cdecl strlen(const char *s);
extern int __cdecl fflush(UCRT_FILE *f);
extern errno_t __cdecl _sopen_s(int *pfh, const char *path, int oflag, int shflag, int pmode);
extern errno_t __cdecl _wsopen_s(int *pfh, const wchar_t *path, int oflag, int shflag, int pmode);

extern int __cdecl __stdio_common_vfprintf(uint64_t opt, UCRT_FILE *f, const char *fmt, void *loc,
                                           va_list ap);
extern int __cdecl __stdio_common_vfwprintf(uint64_t opt, UCRT_FILE *f, const wchar_t *fmt,
                                            void *loc, va_list ap);
extern int __cdecl __stdio_common_vsprintf(uint64_t opt, char *buf, size_t cnt, const char *fmt,
                                           void *loc, va_list ap);
extern int __cdecl __stdio_common_vsprintf_s(uint64_t opt, char *buf, size_t cnt, const char *fmt,
                                             void *loc, va_list ap);
extern int __cdecl __stdio_common_vsnprintf_s(uint64_t opt, char *buf, size_t cnt, size_t maxcnt,
                                              const char *fmt, void *loc, va_list ap);
extern int __cdecl __stdio_common_vswprintf(uint64_t opt, wchar_t *buf, size_t cnt,
                                            const wchar_t *fmt, void *loc, va_list ap);
extern int __cdecl __stdio_common_vswprintf_s(uint64_t opt, wchar_t *buf, size_t cnt,
                                              const wchar_t *fmt, void *loc, va_list ap);
extern int __cdecl __stdio_common_vsnwprintf_s(uint64_t opt, wchar_t *buf, size_t cnt,
                                               size_t maxcnt, const wchar_t *fmt, void *loc,
                                               va_list ap);
extern int __cdecl __stdio_common_vsscanf(uint64_t opt, const char *s, size_t len, const char *fmt,
                                          void *loc, va_list ap);
extern int __cdecl __stdio_common_vfscanf(uint64_t opt, UCRT_FILE *f, const char *fmt, void *loc,
                                          va_list ap);
extern int __cdecl __stdio_common_vfwscanf(uint64_t opt, UCRT_FILE *f, const wchar_t *fmt,
                                           void *loc, va_list ap);
extern int __cdecl __stdio_common_vswscanf(uint64_t opt, const wchar_t *s, size_t len,
                                           const wchar_t *fmt, void *loc, va_list ap);

/* Legacy MSVCRT printf/scanf option masks */
#define MSV_PF_BASE \
    (U_PF_LEGACY_WIDE_SPECIFIERS | U_PF_LEGACY_MSVCRT_COMPAT | U_PF_LEGACY_THREE_DIGIT_EXPONENT)
#define MSV_PF_LEG  (MSV_PF_BASE | U_PF_LEGACY_VSPRINTF_NULL_TERM)
#define MSV_PF_STD  (MSV_PF_BASE | U_PF_STANDARD_SNPRINTF)
#define MSV_SF_BASE (U_SF_LEGACY_WIDE_SPECIFIERS | U_SF_LEGACY_MSVCRT_COMPAT)

/* --------------------------------------------------- Startup helpers */

typedef struct msv_startupinfo {
    int newmode;
} msv_startupinfo;

int __cdecl msv___getmainargs(int *argc, char ***argv, char ***env, int doWildCard,
                              msv_startupinfo *startInfo)
{
    _configure_narrow_argv(doWildCard ? 2 : 1);
    _initialize_narrow_environment();

    if (argc) {
        *argc = *__p___argc();
    }

    if (argv) {
        *argv = *__p___argv();
    }

    if (env) {
        *env = *__p__environ();
    }

    if (startInfo) {
        _set_new_mode(startInfo->newmode);
    }

    return 0;
}

int __cdecl msv___wgetmainargs(int *argc, wchar_t ***argv, wchar_t ***env, int doWildCard,
                               msv_startupinfo *startInfo)
{
    _configure_wide_argv(doWildCard ? 2 : 1);
    _initialize_wide_environment();

    if (argc) {
        *argc = *__p___argc();
    }

    if (argv) {
        *argv = *__p___wargv();
    }

    if (env) {
        *env = *__p__wenviron();
    }

    if (startInfo) {
        _set_new_mode(startInfo->newmode);
    }

    return 0;
}

int __cdecl msv__XcptFilter(unsigned long exc_code, PEXCEPTION_POINTERS info)
{
    (void)exc_code;
    (void)info;
    return EXCEPTION_CONTINUE_SEARCH;
}

int __cdecl msv_fprintf(UCRT_FILE *f, const char *fmt, ...);

void __cdecl msv__amsg_exit(int rterrnum)
{
    msv_fprintf(__acrt_iob_func(STDERR_FILENO), "runtime error R%04d\n", rterrnum);
    fflush(__acrt_iob_func(STDERR_FILENO));
    _exit(255);
}

/* --------------------------------------------------- Legacy numbered locks */

static CRITICAL_SECTION g_msv_locks[64];
static volatile LONG g_msv_locks_state = 0;

static void msv_ensure_locks(void)
{
    if (InterlockedCompareExchange(&g_msv_locks_state, 1, 0) == 0) {
        for (int i = 0; i < 64; ++i) {
            InitializeCriticalSection(&g_msv_locks[i]);
        }
        InterlockedExchange(&g_msv_locks_state, 2);
    } else {
        while (InterlockedCompareExchange(&g_msv_locks_state, 2, 2) != 2) {
            Sleep(0);
        }
    }
}

void __cdecl msv__lock(int locknum)
{
    msv_ensure_locks();
    EnterCriticalSection(&g_msv_locks[locknum & 63]);
}

void __cdecl msv__unlock(int locknum)
{
    if (InterlockedCompareExchange(&g_msv_locks_state, 2, 2) == 2) {
        LeaveCriticalSection(&g_msv_locks[locknum & 63]);
    }
}

/* --------------------------------------------------- _onexit / __dllonexit / atexit */

static UCRT_ONEXIT_TABLE g_msv_onexit_table;
static volatile LONG g_msv_onexit_ready = 0;

static void __cdecl msv_run_onexit_table(void) { _execute_onexit_table(&g_msv_onexit_table); }

static void msv_ensure_onexit(void)
{
    if (InterlockedCompareExchange(&g_msv_onexit_ready, 1, 0) == 0) {
        _initialize_onexit_table(&g_msv_onexit_table);
        _crt_atexit(msv_run_onexit_table);
        InterlockedExchange(&g_msv_onexit_ready, 2);
    } else {
        while (InterlockedCompareExchange(&g_msv_onexit_ready, 2, 2) != 2) {
            Sleep(0);
        }
    }
}

ucrt_onexit_t __cdecl msv__onexit(ucrt_onexit_t func)
{
    if (!func) {
        return NULL;
    }

    msv_ensure_onexit();
    return _register_onexit_function(&g_msv_onexit_table, func) == 0 ? func : NULL;
}

int __cdecl msv_atexit(void(__cdecl *func)(void)) { return _crt_atexit(func); }

ucrt_onexit_t __cdecl msv___dllonexit(ucrt_onexit_t func, ucrt_onexit_t **pbegin,
                                      ucrt_onexit_t **pend)
{
    if (!func || !pbegin || !pend) {
        return NULL;
    }

    msv__lock(8);

    if (!*pbegin || !*pend) {
        msv__unlock(8);
        return NULL;
    }

    ucrt_onexit_t *begin = *pbegin;
    ucrt_onexit_t *end = *pend;
    size_t used = (size_t)(end - begin);

    size_t old_size = _msize(begin);
    if (old_size == (size_t)-1) {
        old_size = used * sizeof(ucrt_onexit_t);
    }

    if ((used + 1) * sizeof(ucrt_onexit_t) > old_size) {
        size_t new_count = old_size / sizeof(ucrt_onexit_t);
        new_count = new_count < 32 ? 32 : new_count * 2;

        ucrt_onexit_t *new_begin =
            (ucrt_onexit_t *)realloc(begin, new_count * sizeof(ucrt_onexit_t));
        if (!new_begin) {
            msv__unlock(8);
            return NULL;
        }

        begin = new_begin;
        end = begin + used;
        *pbegin = begin;
    }

    *end++ = func;
    *pend = end;
    msv__unlock(8);
    return func;
}

/* --------------------------------------------------- Legacy C++ exception & type_info */

typedef struct msv_exception {
    const void *const *vtable;
    const char *what;
    int do_free;
} msv_exception;

void __cdecl msv_exc_dtor(msv_exception *self);
const char *__cdecl msv_exc_what(const msv_exception *self);

static void *__cdecl msv_exc_scalar_dtor(msv_exception *self, unsigned int flags)
{
    msv_exc_dtor(self);

    if ((flags & 1u) && self) {
        free(self);
    }

    return self;
}

/* Minimal RTTI CompleteObjectLocator at vtable[-1] for legacy std::exception */
extern IMAGE_DOS_HEADER __ImageBase;
typedef struct {
    const void *pVFTable;
    void *spare;
    char name[32];
} msv_td_t;
typedef struct {
    int32_t pTD;
    uint32_t numBases;
    int32_t mdisp, pdisp, vdisp;
    uint32_t attr;
    int32_t pCHD;
} msv_bcd_t;
typedef struct {
    uint32_t sig, attr, numBases;
    int32_t pBCA;
} msv_chd_t;
typedef struct {
    uint32_t sig, off, cdOff;
    int32_t pTD, pCHD, pSelf;
} msv_col_t;

static msv_td_t g_msv_exc_td = {NULL, NULL, ".?AVexception@@"};
static msv_bcd_t g_msv_exc_bcd;
static int32_t g_msv_exc_bca[1];
static msv_chd_t g_msv_exc_chd;
static msv_col_t g_msv_exc_col;

static const void *const g_msv_exc_vtable_full[3] = {
    (const void *)&g_msv_exc_col,      /* vtable[-1]: RTTI locator */
    (const void *)msv_exc_scalar_dtor, /* vtable[0]: deleting dtor */
    (const void *)msv_exc_what,        /* vtable[1]: what() */
};

static void msv_init_exc_rtti(void)
{
    const char *base = (const char *)&__ImageBase;
    g_msv_exc_bcd.pTD = (int32_t)((const char *)&g_msv_exc_td - base);
    g_msv_exc_bcd.numBases = 0;
    g_msv_exc_bcd.mdisp = 0;
    g_msv_exc_bcd.pdisp = -1;
    g_msv_exc_bcd.vdisp = 0;
    g_msv_exc_bcd.attr = 0;
    g_msv_exc_bcd.pCHD = (int32_t)((const char *)&g_msv_exc_chd - base);
    g_msv_exc_bca[0] = (int32_t)((const char *)&g_msv_exc_bcd - base);
    g_msv_exc_chd.sig = 0;
    g_msv_exc_chd.attr = 0;
    g_msv_exc_chd.numBases = 1;
    g_msv_exc_chd.pBCA = (int32_t)((const char *)g_msv_exc_bca - base);
    g_msv_exc_col.sig = 1;
    g_msv_exc_col.off = 0;
    g_msv_exc_col.cdOff = 0;
    g_msv_exc_col.pTD = (int32_t)((const char *)&g_msv_exc_td - base);
    g_msv_exc_col.pCHD = (int32_t)((const char *)&g_msv_exc_chd - base);
    g_msv_exc_col.pSelf = (int32_t)((const char *)&g_msv_exc_col - base);
}

msv_exception *__cdecl msv_exc_ctor(msv_exception *self)
{
    if (self) {
        self->vtable = &g_msv_exc_vtable_full[1];
        self->what = NULL;
        self->do_free = 0;
    }

    return self;
}

msv_exception *__cdecl msv_exc_ctor_str(msv_exception *self, const char *const *pwhat)
{
    if (self) {
        self->vtable = &g_msv_exc_vtable_full[1];
        self->what = NULL;
        self->do_free = 0;

        if (pwhat && *pwhat) {
            size_t len = strlen(*pwhat) + 1;

            char *copy = (char *)malloc(len);
            if (copy) {
                memcpy(copy, *pwhat, len);
                self->what = copy;
                self->do_free = 1;
            }
        }
    }

    return self;
}

msv_exception *__cdecl msv_exc_copy_ctor(msv_exception *self, const msv_exception *other)
{
    if (self) {
        self->vtable = &g_msv_exc_vtable_full[1];
        self->what = NULL;
        self->do_free = 0;

        if (other && other->what) {
            if (other->do_free) {
                size_t len = strlen(other->what) + 1;

                char *copy = (char *)malloc(len);
                if (copy) {
                    memcpy(copy, other->what, len);
                    self->what = copy;
                    self->do_free = 1;
                }
            } else {
                self->what = other->what;
                self->do_free = 0;
            }
        }
    }

    return self;
}

void __cdecl msv_exc_dtor(msv_exception *self)
{
    if (self) {
        self->vtable = &g_msv_exc_vtable_full[1];

        if (self->do_free && self->what) {
            free((void *)self->what);
        }

        self->what = NULL;
        self->do_free = 0;
    }
}

const char *__cdecl msv_exc_what(const msv_exception *self)
{
    return (self && self->what) ? self->what : "Unknown exception";
}

void __cdecl msv_type_info_dtor(void *self) { (void)self; }

/* --------------------------------------------------- Legacy formatted stdio (explicit MSVCRT
 * flags) */

int __cdecl msv_vfprintf(UCRT_FILE *f, const char *fmt, va_list ap)
{
    return __stdio_common_vfprintf(MSV_PF_BASE, f, fmt, NULL, ap);
}

int __cdecl msv_vfwprintf(UCRT_FILE *f, const wchar_t *fmt, va_list ap)
{
    return __stdio_common_vfwprintf(MSV_PF_BASE, f, fmt, NULL, ap);
}

int __cdecl msv_vfscanf(UCRT_FILE *f, const char *fmt, va_list ap)
{
    return __stdio_common_vfscanf(MSV_SF_BASE, f, fmt, NULL, ap);
}

int __cdecl msv_vfwscanf(UCRT_FILE *f, const wchar_t *fmt, va_list ap)
{
    return __stdio_common_vfwscanf(MSV_SF_BASE, f, fmt, NULL, ap);
}

int __cdecl msv_fprintf(UCRT_FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vfprintf(MSV_PF_BASE, f, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_fwprintf(UCRT_FILE *f, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vfwprintf(MSV_PF_BASE, f, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_fwprintf_s(UCRT_FILE *f, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vfwprintf(MSV_PF_BASE, f, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_fscanf(UCRT_FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vfscanf(MSV_SF_BASE, f, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_fwscanf(UCRT_FILE *f, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vfwscanf(MSV_SF_BASE, f, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_vprintf(const char *fmt, va_list ap)
{
    return __stdio_common_vfprintf(MSV_PF_BASE, __acrt_iob_func(1), fmt, NULL, ap);
}

int __cdecl msv_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv_vprintf(fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_vwprintf(const wchar_t *fmt, va_list ap)
{
    return __stdio_common_vfwprintf(MSV_PF_BASE, __acrt_iob_func(1), fmt, NULL, ap);
}

int __cdecl msv_wprintf(const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv_vwprintf(fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_vsprintf(char *buf, const char *fmt, va_list ap)
{
    return __stdio_common_vsprintf(MSV_PF_LEG, buf, (size_t)-1, fmt, NULL, ap);
}

int __cdecl msv_sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv_vsprintf(buf, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_vsprintf_s(char *buf, size_t n, const char *fmt, va_list ap)
{
    return __stdio_common_vsprintf_s(MSV_PF_BASE, buf, n, fmt, NULL, ap);
}

int __cdecl msv_sprintf_s(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv_vsprintf_s(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_vsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    return __stdio_common_vsprintf(MSV_PF_STD, buf, n, fmt, NULL, ap);
}

int __cdecl msv_snprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv_vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv__vsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    return __stdio_common_vsprintf(MSV_PF_LEG, buf, n, fmt, NULL, ap);
}

int __cdecl msv__snprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv__vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv__vsnprintf_s(char *buf, size_t n, size_t maxc, const char *fmt, va_list ap)
{
    return __stdio_common_vsnprintf_s(MSV_PF_BASE, buf, n, maxc, fmt, NULL, ap);
}

int __cdecl msv__snprintf_s(char *buf, size_t n, size_t maxc, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv__vsnprintf_s(buf, n, maxc, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv__vscprintf(const char *fmt, va_list ap)
{
    return __stdio_common_vsprintf(MSV_PF_STD, NULL, 0, fmt, NULL, ap);
}

int __cdecl msv__scprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vsprintf(MSV_PF_STD, NULL, 0, fmt, NULL, ap);
    va_end(ap);
    return r;
}

/* Legacy MSVCRT 2-arg swprintf / vswprintf (no buffer count parameter!) */
int __cdecl msv_vswprintf(wchar_t *buf, const wchar_t *fmt, va_list ap)
{
    return __stdio_common_vswprintf(MSV_PF_LEG, buf, (size_t)-1, fmt, NULL, ap);
}

int __cdecl msv_swprintf(wchar_t *buf, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv_vswprintf(buf, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_vswprintf_s(wchar_t *buf, size_t n, const wchar_t *fmt, va_list ap)
{
    return __stdio_common_vswprintf_s(MSV_PF_BASE, buf, n, fmt, NULL, ap);
}

int __cdecl msv_swprintf_s(wchar_t *buf, size_t n, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv_vswprintf_s(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv__vsnwprintf(wchar_t *buf, size_t n, const wchar_t *fmt, va_list ap)
{
    return __stdio_common_vswprintf(MSV_PF_LEG, buf, n, fmt, NULL, ap);
}

int __cdecl msv__snwprintf(wchar_t *buf, size_t n, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv__vsnwprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv__vsnwprintf_s(wchar_t *buf, size_t n, size_t maxc, const wchar_t *fmt, va_list ap)
{
    return __stdio_common_vsnwprintf_s(MSV_PF_BASE, buf, n, maxc, fmt, NULL, ap);
}

int __cdecl msv__snwprintf_s(wchar_t *buf, size_t n, size_t maxc, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = msv__vsnwprintf_s(buf, n, maxc, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl msv__vscwprintf(const wchar_t *fmt, va_list ap)
{
    return __stdio_common_vswprintf(MSV_PF_STD, NULL, 0, fmt, NULL, ap);
}

int __cdecl msv__scwprintf(const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vswprintf(MSV_PF_STD, NULL, 0, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_sscanf(const char *s, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vsscanf(MSV_SF_BASE, s, (size_t)-1, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_scanf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vfscanf(MSV_SF_BASE, __acrt_iob_func(0), fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_swscanf(const wchar_t *s, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vswscanf(MSV_SF_BASE, s, (size_t)-1, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl msv_wscanf(const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = __stdio_common_vfwscanf(MSV_SF_BASE, __acrt_iob_func(0), fmt, NULL, ap);
    va_end(ap);
    return r;
}

/* --------------------------------------------------- Variadic _sopen / _wsopen */

int __cdecl msv__sopen(const char *path, int oflag, int shflag, ...)
{
    int pmode = 0;

    if (oflag & U_O_CREAT) {
        va_list ap;
        va_start(ap, shflag);
        pmode = va_arg(ap, int);
        va_end(ap);
    }

    int fd = -1;
    return _sopen_s(&fd, path, oflag, shflag, pmode) == 0 ? fd : -1;
}

int __cdecl msv__wsopen(const wchar_t *path, int oflag, int shflag, ...)
{
    int pmode = 0;

    if (oflag & U_O_CREAT) {
        va_list ap;
        va_start(ap, shflag);
        pmode = va_arg(ap, int);
        va_end(ap);
    }

    int fd = -1;
    return _wsopen_s(&fd, path, oflag, shflag, pmode) == 0 ? fd : -1;
}

/* --------------------------------------------------- x86-32 legacy MSVCRT intrinsics */
#ifdef _M_IX86
extern double __cdecl pow(double x, double y);
extern double __cdecl sin(double x);
extern double __cdecl cos(double x);
extern double __cdecl tan(double x);
extern double __cdecl sqrt(double x);
extern double __cdecl log(double x);
extern double __cdecl log10(double x);
extern double __cdecl exp(double x);
extern double __cdecl atan(double x);
extern double __cdecl atan2(double y, double x);
extern double __cdecl fmod(double x, double y);
#pragma function(pow, sin, cos, tan, sqrt, log, log10, exp, atan, atan2, fmod)

int _fltused = 1;
int msv__adjust_fdiv = 0;

void *__cdecl msv_op_new(size_t sz) { return malloc(sz ? sz : 1); }

void __cdecl msv_op_delete(void *p) { free(p); }

static double __cdecl ci_pow(double a, double b) { return pow(a, b); }
static double __cdecl ci_atan2(double a, double b) { return atan2(a, b); }
static double __cdecl ci_fmod(double a, double b) { return fmod(a, b); }
static double __cdecl ci_sin(double a) { return sin(a); }
static double __cdecl ci_cos(double a) { return cos(a); }
static double __cdecl ci_tan(double a) { return tan(a); }
static double __cdecl ci_sqrt(double a) { return sqrt(a); }
static double __cdecl ci_log(double a) { return log(a); }
static double __cdecl ci_log10(double a) { return log10(a); }
static double __cdecl ci_exp(double a) { return exp(a); }
static double __cdecl ci_atan(double a) { return atan(a); }

/* MSVC x86 _CI* x87 intrinsics preserve EAX/ECX/EDX and return double in ST(0). */
#define DEF_CI_BIN(name, fn)                                  \
    __declspec(naked) void __cdecl name(void)                 \
    {                                                         \
        __asm { push eax }                                      \
        __asm { push ecx }                                    \
        __asm { push edx }                                      \
        __asm {sub esp, 16} __asm { fstp qword ptr[esp + 8] } \
        __asm { fstp qword ptr [esp + 0] }                          \
        __asm { call fn }                                     \
        __asm { add esp, 16 }                                    \
        __asm { pop edx }                                     \
        __asm { pop ecx }                                       \
        __asm { pop eax }                                     \
        __asm { ret }                                          \
    }

#define DEF_CI_UN(name, fn)                              \
    __declspec(naked) void __cdecl name(void)            \
    {                                                    \
        __asm { push eax }                                 \
        __asm { push ecx }                               \
        __asm { push edx }                                 \
        __asm {sub esp, 8} __asm { fstp qword ptr[esp] } \
        __asm { call fn }                                  \
        __asm {add esp, 8} __asm { pop edx }             \
        __asm { pop ecx }                                  \
        __asm { pop eax }                                \
        __asm { ret }                                     \
    }

DEF_CI_BIN(msv__CIpow, ci_pow)
DEF_CI_BIN(msv__CIatan2, ci_atan2)
DEF_CI_BIN(msv__CIfmod, ci_fmod)
DEF_CI_UN(msv__CIsin, ci_sin)
DEF_CI_UN(msv__CIcos, ci_cos)
DEF_CI_UN(msv__CItan, ci_tan)
DEF_CI_UN(msv__CIsqrt, ci_sqrt)
DEF_CI_UN(msv__CIlog, ci_log)
DEF_CI_UN(msv__CIlog10, ci_log10)
DEF_CI_UN(msv__CIexp, ci_exp)
DEF_CI_UN(msv__CIatan, ci_atan)

extern void __cdecl terminate(void);
void __cdecl msv_terminate(void) { terminate(); }

#pragma comment(linker, "/alternatename:??2@YAPAXI@Z=_msv_op_new")
#pragma comment(linker, "/alternatename:??3@YAXPAX@Z=_msv_op_delete")
#pragma comment(linker, "/alternatename:??_U@YAPAXI@Z=_msv_op_new")
#pragma comment(linker, "/alternatename:??_V@YAXPAX@Z=_msv_op_delete")
#pragma comment(linker, "/alternatename:?terminate@@YAXXZ=_msv_terminate")
#pragma comment(linker, "/alternatename:??0exception@@QAE@XZ=_msv_exc_ctor")
#pragma comment(linker, "/alternatename:??0exception@@QAE@ABQBD@Z=_msv_exc_ctor_str")
#pragma comment(linker, "/alternatename:??0exception@@QAE@ABV0@@Z=_msv_exc_copy_ctor")
#pragma comment(linker, "/alternatename:??1exception@@UAE@XZ=_msv_exc_dtor")
#pragma comment(linker, "/alternatename:??1type_info@@UAE@XZ=_msv_type_info_dtor")
#pragma comment(linker, "/alternatename:?what@exception@@UBEPBDXZ=_msv_exc_what")
#pragma comment(linker, "/export:??2@YAPAXI@Z")
#pragma comment(linker, "/export:??3@YAXPAX@Z")
#pragma comment(linker, "/export:??_U@YAPAXI@Z")
#pragma comment(linker, "/export:??_V@YAXPAX@Z")
#pragma comment(linker, "/export:?terminate@@YAXXZ")
#pragma comment(linker, "/export:??0exception@@QAE@XZ")
#pragma comment(linker, "/export:??0exception@@QAE@ABQBD@Z")
#pragma comment(linker, "/export:??0exception@@QAE@ABV0@@Z")
#pragma comment(linker, "/export:??1exception@@UAE@XZ")
#pragma comment(linker, "/export:??1type_info@@UAE@XZ")
#pragma comment(linker, "/export:?what@exception@@UBEPBDXZ")
#endif

/* --------------------------------------------------- DllMain */

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;
    (void)reserved;

    if (reason == DLL_PROCESS_ATTACH) {
        msv_init_exc_rtti();
        _initialize_narrow_environment();
        _initialize_wide_environment();
    }

    return TRUE;
}

/* ucrt_core.c -- PetraOS UCRT startup, PTD, errno, atexit/onexit, argv, env,
 * threads, heap, signals, qsort/bsearch/rand, and DllMain for PetraOS ucrtbase.dll.
 */
#include "ucrt_int.h"

int _fltused = 1;

/* External init hooks from sibling modules */
extern void ucrt_math_init(void);

/* --------------------------------------------------- Shared global state (also forwarded by
 * msvcrt.dll) */

int g_ucrt_fmode = U_O_TEXT;
int g_ucrt_commode = 0;
int g_ucrt_argc = 0;
char **g_ucrt_argv = NULL;
wchar_t **g_ucrt_wargv = NULL;
char **g_ucrt_environ = NULL;
wchar_t **g_ucrt_wenviron = NULL;
char **g_ucrt_initenv = NULL;
wchar_t **g_ucrt_winitenv = NULL;
char *g_ucrt_acmdln = NULL;
wchar_t *g_ucrt_wcmdln = NULL;
char *g_ucrt_pgmptr = NULL;
wchar_t *g_ucrt_wpgmptr = NULL;
int g_ucrt_mb_cur_max = 1;
const uint16_t *g_ucrt_pctype_ptr = &g_ucrt_pctype_table[128];

static char g_pgmptr_buf[UCRT_PATH_MAX];
static wchar_t g_wpgmptr_buf[UCRT_PATH_MAX];
static int g_app_type = 0;
static int g_new_mode = 0;
static unsigned int g_abort_behavior = 1;

typedef int(__cdecl *ucrt_new_handler_t)(size_t);
typedef void(__cdecl *ucrt_inv_param_t)(const wchar_t *, const wchar_t *, const wchar_t *,
                                        unsigned int, uintptr_t);
typedef void(__stdcall *ucrt_tls_atexit_cb_t)(void *, unsigned long, void *);

static ucrt_new_handler_t g_new_handler = NULL;
static ucrt_inv_param_t g_inv_param_handler = NULL;
static ucrt_tls_atexit_cb_t g_tls_atexit_cb = NULL;
static ucrt_sig_handler_t g_sig_handlers[24];
static SRWLOCK g_core_lock = SRWLOCK_INIT;

const char *g_ucrt_sys_errlist[] = {
    "No error",
    "Operation not permitted",
    "No such file or directory",
    "No such process",
    "Interrupted function call",
    "Input/output error",
    "No such device or address",
    "Arg list too long",
    "Exec format error",
    "Bad file descriptor",
    "No child processes",
    "Resource temporarily unavailable",
    "Not enough space",
    "Permission denied",
    "Bad address",
    "Unknown error",
    "Resource device",
    "File exists",
    "Improper link",
    "No such device",
    "Not a directory",
    "Is a directory",
    "Invalid argument",
    "Too many open files in system",
    "Too many open files",
    "Inappropriate I/O control operation",
    "Unknown error",
    "File too large",
    "No space left on device",
    "Invalid seek",
    "Read-only file system",
    "Too many links",
    "Broken pipe",
    "Domain error",
    "Result too large",
    "Unknown error",
    "Resource deadlock avoided",
    "Unknown error",
    "Filename too long",
    "No locks available",
    "Function not implemented",
    "Directory not empty",
    "Illegal byte sequence",
};
int g_ucrt_sys_nerr = (int)(sizeof(g_ucrt_sys_errlist) / sizeof(g_ucrt_sys_errlist[0]));

/* --------------------------------------------------- Per-thread data (PTD) */

static DWORD g_ucrt_fls = FLS_OUT_OF_INDEXES;
static SRWLOCK g_ptd_lock = SRWLOCK_INIT;
static UCRT_PTD *g_ptd_freelist = NULL;
static UCRT_PTD g_ptd_fallback;

static VOID NTAPI ucrt_ptd_fls_cb(PVOID data)
{
    UCRT_PTD *p = (UCRT_PTD *)data;
    if (!p || p == &g_ptd_fallback) {
        return;
    }

    AcquireSRWLockExclusive(&g_ptd_lock);
    p->free_next = g_ptd_freelist;
    g_ptd_freelist = p;
    ReleaseSRWLockExclusive(&g_ptd_lock);
}

static void ucrt_ensure_fls(void)
{
    if (g_ucrt_fls != FLS_OUT_OF_INDEXES) {
        return;
    }

    AcquireSRWLockExclusive(&g_ptd_lock);

    if (g_ucrt_fls == FLS_OUT_OF_INDEXES) {
        g_ucrt_fls = FlsAlloc(ucrt_ptd_fls_cb);
    }

    ReleaseSRWLockExclusive(&g_ptd_lock);
}

UCRT_PTD *ucrt_get_ptd(void)
{
    DWORD saved_err = GetLastError();
    ucrt_ensure_fls();

    if (g_ucrt_fls == FLS_OUT_OF_INDEXES) {
        SetLastError(saved_err);
        return &g_ptd_fallback;
    }

    UCRT_PTD *p = (UCRT_PTD *)FlsGetValue(g_ucrt_fls);
    if (!p) {
        AcquireSRWLockExclusive(&g_ptd_lock);

        if (g_ptd_freelist) {
            p = g_ptd_freelist;
            g_ptd_freelist = p->free_next;
        }

        ReleaseSRWLockExclusive(&g_ptd_lock);

        if (!p) {
            p = (UCRT_PTD *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(UCRT_PTD));
        } else {
            ucrt_mzero(p, sizeof(UCRT_PTD));
        }

        if (p) {
            p->rand_seed = 1;
            FlsSetValue(g_ucrt_fls, p);
        } else {
            p = &g_ptd_fallback;
        }
    }

    SetLastError(saved_err);
    return p;
}

int *__cdecl ucrt_errno_ptr(void) { return &ucrt_get_ptd()->errno_val; }

unsigned long *__cdecl ucrt_doserrno_ptr(void) { return &ucrt_get_ptd()->doserrno_val; }

errno_t __cdecl ucrt_set_errno(int value)
{
    ucrt_get_ptd()->errno_val = value;
    return 0;
}

errno_t __cdecl ucrt_get_errno(int *pValue)
{
    if (!pValue) {
        ucrt_get_ptd()->errno_val = U_EINVAL;
        return U_EINVAL;
    }

    *pValue = ucrt_get_ptd()->errno_val;
    return 0;
}

void ucrt_set_errno_from_win32(DWORD err)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    ptd->doserrno_val = err;
    switch (err) {
    case ERROR_SUCCESS: ptd->errno_val = 0; break;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_NO_MORE_FILES:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_PATHNAME: ptd->errno_val = U_ENOENT; break;
    case ERROR_TOO_MANY_OPEN_FILES: ptd->errno_val = U_EMFILE; break;
    case ERROR_ACCESS_DENIED:
    case ERROR_CURRENT_DIRECTORY:
    case ERROR_WRITE_PROTECT:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION: ptd->errno_val = U_EACCES; break;
    case ERROR_INVALID_HANDLE: ptd->errno_val = U_EBADF; break;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY: ptd->errno_val = U_ENOMEM; break;
    case ERROR_NOT_SAME_DEVICE: ptd->errno_val = U_EXDEV; break;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: ptd->errno_val = U_EEXIST; break;
    case ERROR_DIR_NOT_EMPTY: ptd->errno_val = U_ENOTEMPTY; break;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: ptd->errno_val = U_ENOSPC; break;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA: ptd->errno_val = U_EPIPE; break;
    case ERROR_FILENAME_EXCED_RANGE: ptd->errno_val = U_ENAMETOOLONG; break;
    case ERROR_DIRECTORY: ptd->errno_val = U_ENOTDIR; break;
    default: ptd->errno_val = U_EINVAL; break;
    }
}

char **__cdecl ucrt_sys_errlist_func(void) { return (char **)g_ucrt_sys_errlist; }
int *__cdecl ucrt_sys_nerr_func(void) { return &g_ucrt_sys_nerr; }

/* --------------------------------------------------- Heap (direct ProcessHeap, zero header) */

int __cdecl ucrt_callnewh(size_t sz)
{
    ucrt_new_handler_t h = (ucrt_new_handler_t)InterlockedCompareExchangePointer(
        (PVOID volatile *)&g_new_handler, NULL, NULL);
    if (h) {
        return h(sz);
    }

    return 0;
}

int __cdecl ucrt_set_new_mode(int mode)
{
    int prev = g_new_mode;
    g_new_mode = mode;
    return prev;
}

int __cdecl ucrt_query_new_mode(void) { return g_new_mode; }

void *__cdecl ucrt_set_new_handler(void *fn)
{
    return InterlockedExchangePointer((PVOID volatile *)&g_new_handler, fn);
}

void *__cdecl ucrt_malloc(size_t sz)
{
    size_t req = sz ? sz : 1;
    for (;;) {
        void *p = HeapAlloc(GetProcessHeap(), 0, req);
        if (p) {
            return p;
        }

        if (!g_new_mode || !ucrt_callnewh(sz)) {
            *ucrt_errno_ptr() = U_ENOMEM;
            return NULL;
        }
    }
}

void *__cdecl ucrt_calloc(size_t cnt, size_t sz)
{
    if (cnt && sz > ((size_t)-1) / cnt) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return NULL;
    }

    size_t total = cnt * sz;
    size_t req = total ? total : 1;
    for (;;) {
        void *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, req);
        if (p) {
            return p;
        }

        if (!g_new_mode || !ucrt_callnewh(total)) {
            *ucrt_errno_ptr() = U_ENOMEM;
            return NULL;
        }
    }
}

void *__cdecl ucrt_realloc(void *ptr, size_t sz)
{
    if (!ptr) {
        return ucrt_malloc(sz);
    }

    if (sz == 0) {
        HeapFree(GetProcessHeap(), 0, ptr);
        return NULL;
    }

    for (;;) {
        void *p = HeapReAlloc(GetProcessHeap(), 0, ptr, sz);
        if (p) {
            return p;
        }

        if (!g_new_mode || !ucrt_callnewh(sz)) {
            *ucrt_errno_ptr() = U_ENOMEM;
            return NULL;
        }
    }
}

void *__cdecl ucrt_recalloc(void *ptr, size_t cnt, size_t sz)
{
    if (cnt && sz > ((size_t)-1) / cnt) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return NULL;
    }

    size_t new_sz = cnt * sz;
    size_t old_sz = ptr ? ucrt_msize(ptr) : 0;

    void *p = ucrt_realloc(ptr, new_sz);
    if (p && new_sz > old_sz) {
        ucrt_mzero((char *)p + old_sz, new_sz - old_sz);
    }

    return p;
}

void __cdecl ucrt_free(void *ptr)
{
    if (ptr) {
        HeapFree(GetProcessHeap(), 0, ptr);
    }
}

size_t __cdecl ucrt_msize(void *ptr)
{
    if (!ptr) {
        *ucrt_errno_ptr() = U_EINVAL;
        return (size_t)-1;
    }

    SIZE_T s = HeapSize(GetProcessHeap(), 0, ptr);
    return s == (SIZE_T)-1 ? (size_t)-1 : (size_t)s;
}

int __cdecl ucrt_heapmin(void) { return 0; }

void *__cdecl ucrt_aligned_offset_malloc(size_t sz, size_t align, size_t offset)
{
    if (align == 0) {
        align = sizeof(void *);
    }

    if ((align & (align - 1)) != 0 || (offset != 0 && offset >= sz)) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    if (align < sizeof(void *)) {
        align = sizeof(void *);
    }

    size_t extra = align + sizeof(void *) * 2;
    if (sz > ((size_t)-1) - extra) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return NULL;
    }

    uintptr_t raw = (uintptr_t)ucrt_malloc(sz + extra);
    if (!raw) {
        return NULL;
    }

    uintptr_t p = (raw + sizeof(void *) * 2 + offset + (align - 1)) & ~(align - 1);
    p -= offset;
    ((void **)p)[-1] = (void *)raw;
    ((size_t *)p)[-2] = sz;
    return (void *)p;
}

void *__cdecl ucrt_aligned_malloc(size_t sz, size_t align)
{
    return ucrt_aligned_offset_malloc(sz, align, 0);
}

void __cdecl ucrt_aligned_free(void *ptr)
{
    if (!ptr) {
        return;
    }

    void *raw = ((void **)ptr)[-1];
    ucrt_free(raw);
}

void *__cdecl ucrt_aligned_realloc(void *ptr, size_t sz, size_t align)
{
    if (!ptr) {
        return ucrt_aligned_malloc(sz, align);
    }

    if (sz == 0) {
        ucrt_aligned_free(ptr);
        return NULL;
    }

    size_t old_sz = ((size_t *)ptr)[-2];

    void *np = ucrt_aligned_malloc(sz, align);
    if (!np) {
        return NULL;
    }

    ucrt_mcopy(np, ptr, old_sz < sz ? old_sz : sz);
    ucrt_aligned_free(ptr);
    return np;
}

/* --------------------------------------------------- Startup, initterm, onexit, exit */

typedef void(__cdecl *pvfv_t)(void);
typedef int(__cdecl *pifv_t)(void);

void __cdecl ucrt_initterm(pvfv_t *first, pvfv_t *last)
{
    for (pvfv_t *p = first; p < last; p++) {
        if (*p) {
            (*p)();
        }
    }
}

int __cdecl ucrt_initterm_e(pifv_t *first, pifv_t *last)
{
    for (pifv_t *p = first; p < last; p++) {
        if (*p) {
            int r = (*p)();
            if (r != 0) {
                return r;
            }
        }
    }
    return 0;
}

static SRWLOCK g_onexit_lock = SRWLOCK_INIT;
static SRWLOCK g_exit_lock = SRWLOCK_INIT;
static volatile LONG g_exit_owner = 0;
static UCRT_ONEXIT_TABLE g_atexit_table;
static UCRT_ONEXIT_TABLE g_quick_exit_table;

int __cdecl ucrt_initialize_onexit_table(UCRT_ONEXIT_TABLE *table)
{
    if (!table) {
        return -1;
    }

    table->_first = NULL;
    table->_last = NULL;
    table->_end = NULL;
    return 0;
}

int __cdecl ucrt_register_onexit_function(UCRT_ONEXIT_TABLE *table, ucrt_onexit_t fn)
{
    if (!table) {
        return -1;
    }

    if (!fn) {
        return 0;
    }

    AcquireSRWLockExclusive(&g_onexit_lock);

    if (table->_last == table->_end) {
        size_t used = (size_t)(table->_last - table->_first);
        size_t cap = (size_t)(table->_end - table->_first);
        size_t ncap = cap ? cap * 2 : 32;

        ucrt_onexit_t *nb =
            (ucrt_onexit_t *)ucrt_realloc(table->_first, ncap * sizeof(ucrt_onexit_t));
        if (!nb) {
            ReleaseSRWLockExclusive(&g_onexit_lock);
            return -1;
        }

        table->_first = nb;
        table->_last = nb + used;
        table->_end = nb + ncap;
    }

    *table->_last++ = fn;
    ReleaseSRWLockExclusive(&g_onexit_lock);
    return 0;
}

/* LIFO execution tolerating new registrations during execution. */
int __cdecl ucrt_execute_onexit_table(UCRT_ONEXIT_TABLE *table)
{
    if (!table) {
        return -1;
    }

    for (;;) {
        AcquireSRWLockExclusive(&g_onexit_lock);

        if (!table->_first || table->_last <= table->_first) {
            ucrt_onexit_t *buf = table->_first;
            table->_first = table->_last = table->_end = NULL;
            ReleaseSRWLockExclusive(&g_onexit_lock);

            if (buf) {
                ucrt_free(buf);
            }

            return 0;
        }

        ucrt_onexit_t fn = *(--table->_last);
        ReleaseSRWLockExclusive(&g_onexit_lock);

        if (fn) {
            fn();
        }
    }
}

int __cdecl ucrt_crt_atexit(pvfv_t fn)
{
    return ucrt_register_onexit_function(&g_atexit_table, (ucrt_onexit_t)fn);
}

int __cdecl ucrt_crt_at_quick_exit(pvfv_t fn)
{
    return ucrt_register_onexit_function(&g_quick_exit_table, (ucrt_onexit_t)fn);
}

void __cdecl ucrt_register_tls_atexit(void *cb)
{
    InterlockedExchangePointer((PVOID volatile *)&g_tls_atexit_cb, cb);
}

static void ucrt_run_tls_atexit(void)
{
    ucrt_tls_atexit_cb_t cb =
        (ucrt_tls_atexit_cb_t)InterlockedExchangePointer((PVOID volatile *)&g_tls_atexit_cb, NULL);
    if (cb) {
        cb(NULL, DLL_PROCESS_DETACH, NULL);
    }
}

void __cdecl ucrt_cexit(void)
{
    ucrt_run_tls_atexit();
    ucrt_execute_onexit_table(&g_atexit_table);
    ucrt_flushall();
}

void __cdecl ucrt_c_exit(void) { ucrt_flushall(); }

static void ucrt_acquire_exit_lock(void)
{
    LONG tid = (LONG)GetCurrentThreadId();
    if (tid == 0) {
        tid = 1;
    }

    if (InterlockedCompareExchange(&g_exit_owner, 0, 0) == tid) {
        return; /* Same thread re-entering exit()/quick_exit() from a handler */
    }

    AcquireSRWLockExclusive(&g_exit_lock);
    InterlockedExchange(&g_exit_owner, tid);
}

void __cdecl ucrt_exit(int code)
{
    ucrt_acquire_exit_lock();
    ucrt_cexit();
    ExitProcess((UINT)code);
}

void __cdecl ucrt__exit(int code) { ExitProcess((UINT)code); }

void __cdecl ucrt_quick_exit(int code)
{
    ucrt_acquire_exit_lock();
    ucrt_execute_onexit_table(&g_quick_exit_table);
    ucrt_flushall();
    ExitProcess((UINT)code);
}

void __cdecl ucrt_abort(void)
{
    ucrt_sig_handler_t h = (ucrt_sig_handler_t)InterlockedCompareExchangePointer(
        (PVOID volatile *)&g_sig_handlers[U_SIGABRT], NULL, NULL);
    if (h && h != U_SIG_IGN) {
        InterlockedCompareExchangePointer((PVOID volatile *)&g_sig_handlers[U_SIGABRT], NULL,
                                          (PVOID)h);
        h(U_SIGABRT);
    }

    TerminateProcess(GetCurrentProcess(), 3);
}

void __cdecl ucrt_terminate(void) { ucrt_abort(); }

/* --------------------------------------------------- Invalid parameter, assert, SEH filters */

void __cdecl ucrt_invalid_param_noinfo(void)
{
    UCRT_PTD *ptd = ucrt_get_ptd();

    ucrt_inv_param_t fn = (ucrt_inv_param_t)ptd->tl_invalid_param_handler;
    if (!fn) {
        fn = (ucrt_inv_param_t)InterlockedCompareExchangePointer(
            (PVOID volatile *)&g_inv_param_handler, NULL, NULL);
    }

    if (fn) {
        fn(NULL, NULL, NULL, 0, 0);
        return;
    }
}

void __cdecl ucrt_invalid_param_noinfo_noreturn(void)
{
    ucrt_invalid_param_noinfo();
    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
}

void *__cdecl ucrt_set_invalid_parameter_handler(void *fn)
{
    return InterlockedExchangePointer((PVOID volatile *)&g_inv_param_handler, fn);
}

void *__cdecl ucrt_set_thread_local_invalid_parameter_handler(void *fn)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    void *prev = ptd->tl_invalid_param_handler;
    ptd->tl_invalid_param_handler = fn;
    return prev;
}

unsigned int __cdecl ucrt_set_abort_behavior(unsigned int flags, unsigned int mask)
{
    unsigned int prev = g_abort_behavior;
    g_abort_behavior = (prev & ~mask) | (flags & mask);
    return prev;
}

void __cdecl ucrt_invoke_watson(const wchar_t *expr, const wchar_t *func, const wchar_t *file,
                                unsigned int line, uintptr_t res)
{
    (void)expr;
    (void)func;
    (void)file;
    (void)line;
    (void)res;
    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
}

void __cdecl ucrt_assert(const char *msg, const char *file, unsigned int line)
{
    ucrt_fprintf(ucrt_iob_func(STDERR_FILENO), "Assertion failed: %s, file %s, line %u\n",
                 msg ? msg : "", file ? file : "", line);
    ucrt_fflush(ucrt_iob_func(STDERR_FILENO));
    ucrt_abort();
}

void __cdecl ucrt_wassert(const wchar_t *msg, const wchar_t *file, unsigned int line)
{
    char *am = msg ? ucrt_w2a_alloc(msg) : NULL;
    char *af = file ? ucrt_w2a_alloc(file) : NULL;
    ucrt_assert(am ? am : "", af ? af : "", line);

    if (am) {
        ucrt_free(am);
    }

    if (af) {
        ucrt_free(af);
    }
}

int __cdecl ucrt_seh_filter_exe(unsigned long exc_num, PEXCEPTION_POINTERS ep)
{
    (void)exc_num;
    (void)ep;
    return EXCEPTION_CONTINUE_SEARCH;
}

int __cdecl ucrt_seh_filter_dll(unsigned long exc_num, PEXCEPTION_POINTERS ep)
{
    (void)exc_num;
    (void)ep;
    return EXCEPTION_CONTINUE_SEARCH;
}

int __cdecl ucrt_resetstkoflw(void) { return 1; }

/* --------------------------------------------------- Command line & argv parsing */

static void ucrt_ensure_cmdlines(void)
{
    if (!g_ucrt_acmdln) {
        g_ucrt_acmdln = GetCommandLineA();
    }

    if (!g_ucrt_wcmdln) {
        g_ucrt_wcmdln = GetCommandLineW();
    }

    if (!g_ucrt_pgmptr) {
        DWORD n = GetModuleFileNameA(NULL, g_pgmptr_buf, UCRT_PATH_MAX);
        if (n >= UCRT_PATH_MAX) {
            g_pgmptr_buf[UCRT_PATH_MAX - 1] = '\0';
        }

        g_ucrt_pgmptr = g_pgmptr_buf;
    }

    if (!g_ucrt_wpgmptr) {
        DWORD n = GetModuleFileNameW(NULL, g_wpgmptr_buf, UCRT_PATH_MAX);
        if (n >= UCRT_PATH_MAX) {
            g_wpgmptr_buf[UCRT_PATH_MAX - 1] = L'\0';
        }

        g_ucrt_wpgmptr = g_wpgmptr_buf;
    }
}

/* Standard Windows CRT argv parser (handles quotes & 2N / 2N+1 backslash rules). */
static void parse_cmdline_w(const wchar_t *cmd, int *out_argc, wchar_t ***out_argv)
{
    if (!cmd) {
        cmd = L"";
    }

    size_t len = ucrt_wcslen(cmd);
    size_t max_args = len / 2 + 4;
    wchar_t **argv = (wchar_t **)ucrt_calloc(max_args, sizeof(wchar_t *));

    wchar_t *buf = (wchar_t *)ucrt_malloc((len + 4) * sizeof(wchar_t));
    if (!argv || !buf) {
        if (argv) {
            ucrt_free(argv);
        }

        if (buf) {
            ucrt_free(buf);
        }

        *out_argc = 0;
        *out_argv = NULL;
        return;
    }

    int argc = 0;
    const wchar_t *p = cmd;
    wchar_t *d = buf;

    /* argv[0]: program name (simpler quote rule, no backslash escaping) */
    argv[argc++] = d;
    int in_q = 0;
    while (*p) {
        if (*p == L'"') {
            in_q = !in_q;
            p++;
        } else if (!in_q && (*p == L' ' || *p == L'\t')) {
            break;
        } else {
            *d++ = *p++;
        }
    }
    *d++ = 0;

    for (;;) {
        while (*p == L' ' || *p == L'\t') {
            p++;
        }

        if (!*p) {
            break;
        }

        argv[argc++] = d;
        in_q = 0;
        while (*p) {
            if (!in_q && (*p == L' ' || *p == L'\t')) {
                break;
            }

            if (*p == L'\\') {
                int bs = 0;
                while (*p == L'\\') {
                    bs++;
                    p++;
                }

                if (*p == L'"') {
                    for (int i = 0; i < bs / 2; i++) {
                        *d++ = L'\\';
                    }

                    if (bs & 1) {
                        *d++ = L'"';
                        p++;
                    } else if (in_q && p[1] == L'"') {
                        *d++ = L'"';
                        p += 2;
                    } else {
                        in_q = !in_q;
                        p++;
                    }
                } else {
                    for (int i = 0; i < bs; i++) {
                        *d++ = L'\\';
                    }
                }
            } else if (*p == L'"') {
                if (in_q && p[1] == L'"') {
                    *d++ = L'"';
                    p += 2;
                } else {
                    in_q = !in_q;
                    p++;
                }
            } else {
                *d++ = *p++;
            }
        }
        *d++ = 0;
    }
    argv[argc] = NULL;
    *out_argc = argc;
    *out_argv = argv;
}

int __cdecl ucrt_configure_wide_argv(int mode)
{
    (void)mode;
    AcquireSRWLockExclusive(&g_core_lock);
    ucrt_ensure_cmdlines();

    if (!g_ucrt_wargv) {
        int ac = 0;
        wchar_t **av = NULL;
        parse_cmdline_w(g_ucrt_wcmdln, &ac, &av);
        g_ucrt_argc = ac;
        g_ucrt_wargv = av;
    }

    ReleaseSRWLockExclusive(&g_core_lock);
    return 0;
}

int __cdecl ucrt_configure_narrow_argv(int mode)
{
    ucrt_configure_wide_argv(mode);
    AcquireSRWLockExclusive(&g_core_lock);

    if (!g_ucrt_argv && g_ucrt_wargv) {
        char **av = (char **)ucrt_calloc((size_t)g_ucrt_argc + 1, sizeof(char *));
        if (av) {
            for (int i = 0; i < g_ucrt_argc; i++) {
                av[i] = ucrt_w2a_alloc(g_ucrt_wargv[i]);
            }
            av[g_ucrt_argc] = NULL;
            g_ucrt_argv = av;
        }
    }

    ReleaseSRWLockExclusive(&g_core_lock);
    return 0;
}

char *__cdecl ucrt_get_narrow_winmain_command_line(void)
{
    ucrt_ensure_cmdlines();
    char *p = g_ucrt_acmdln ? g_ucrt_acmdln : "";
    int in_q = 0;
    while (*p) {
        if (*p == '"') {
            in_q = !in_q;
        } else if (!in_q && (*p == ' ' || *p == '\t')) {
            break;
        }

        p++;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

wchar_t *__cdecl ucrt_get_wide_winmain_command_line(void)
{
    ucrt_ensure_cmdlines();
    wchar_t *p = g_ucrt_wcmdln ? g_ucrt_wcmdln : L"";
    int in_q = 0;
    while (*p) {
        if (*p == L'"') {
            in_q = !in_q;
        } else if (!in_q && (*p == L' ' || *p == L'\t')) {
            break;
        }

        p++;
    }
    while (*p == L' ' || *p == L'\t') {
        p++;
    }
    return p;
}

int *__cdecl ucrt_p___argc(void)
{
    ucrt_configure_narrow_argv(1);
    return &g_ucrt_argc;
}
char ***__cdecl ucrt_p___argv(void)
{
    ucrt_configure_narrow_argv(1);
    return &g_ucrt_argv;
}
wchar_t ***__cdecl ucrt_p___wargv(void)
{
    ucrt_configure_wide_argv(1);
    return &g_ucrt_wargv;
}
int *__cdecl ucrt_p__commode(void) { return &g_ucrt_commode; }
int *__cdecl ucrt_p__fmode(void) { return &g_ucrt_fmode; }
char **__cdecl ucrt_p__acmdln(void)
{
    ucrt_ensure_cmdlines();
    return &g_ucrt_acmdln;
}
wchar_t **__cdecl ucrt_p__wcmdln(void)
{
    ucrt_ensure_cmdlines();
    return &g_ucrt_wcmdln;
}
char **__cdecl ucrt_p__pgmptr(void)
{
    ucrt_ensure_cmdlines();
    return &g_ucrt_pgmptr;
}
wchar_t **__cdecl ucrt_p__wpgmptr(void)
{
    ucrt_ensure_cmdlines();
    return &g_ucrt_wpgmptr;
}

errno_t __cdecl ucrt_get_wpgmptr(wchar_t **p)
{
    if (!p) {
        return U_EINVAL;
    }

    ucrt_ensure_cmdlines();
    *p = g_ucrt_wpgmptr;
    return 0;
}

void __cdecl ucrt_set_app_type(int t) { g_app_type = t; }
errno_t __cdecl ucrt_set_fmode(int m)
{
    g_ucrt_fmode = m;
    return 0;
}
errno_t __cdecl ucrt_get_fmode(int *p)
{
    if (!p) {
        return U_EINVAL;
    }

    *p = g_ucrt_fmode;
    return 0;
}

/* --------------------------------------------------- Environment */

int __cdecl ucrt_initialize_wide_environment(void)
{
    AcquireSRWLockExclusive(&g_core_lock);

    if (!g_ucrt_wenviron) {
        LPWCH block = GetEnvironmentStringsW();
        size_t count = 0;

        if (block) {
            for (const wchar_t *p = block; *p; p += ucrt_wcslen(p) + 1) {
                count++;
            }
        }

        wchar_t **env = (wchar_t **)ucrt_calloc(count + 1, sizeof(wchar_t *));
        if (env && block) {
            size_t i = 0;
            for (const wchar_t *p = block; *p && i < count; p += ucrt_wcslen(p) + 1) {
                env[i++] = ucrt_wcsdup(p);
            }
            env[i] = NULL;
        }

        if (block) {
            FreeEnvironmentStringsW(block);
        }

        g_ucrt_wenviron = env;

        if (!g_ucrt_winitenv) {
            g_ucrt_winitenv = env;
        }
    }

    ReleaseSRWLockExclusive(&g_core_lock);
    return 0;
}

int __cdecl ucrt_initialize_narrow_environment(void)
{
    ucrt_initialize_wide_environment();
    AcquireSRWLockExclusive(&g_core_lock);

    if (!g_ucrt_environ && g_ucrt_wenviron) {
        size_t count = 0;
        while (g_ucrt_wenviron[count]) {
            count++;
        }

        char **env = (char **)ucrt_calloc(count + 1, sizeof(char *));
        if (env) {
            for (size_t i = 0; i < count; i++) {
                env[i] = ucrt_w2a_alloc(g_ucrt_wenviron[i]);
            }
            env[count] = NULL;
        }

        g_ucrt_environ = env;

        if (!g_ucrt_initenv) {
            g_ucrt_initenv = env;
        }
    }

    ReleaseSRWLockExclusive(&g_core_lock);
    return 0;
}

char **__cdecl ucrt_get_initial_narrow_environment(void)
{
    ucrt_initialize_narrow_environment();
    return g_ucrt_initenv;
}
wchar_t **__cdecl ucrt_get_initial_wide_environment(void)
{
    ucrt_initialize_wide_environment();
    return g_ucrt_winitenv;
}
char ***__cdecl ucrt_p__environ(void)
{
    ucrt_initialize_narrow_environment();
    return &g_ucrt_environ;
}
wchar_t ***__cdecl ucrt_p__wenviron(void)
{
    ucrt_initialize_wide_environment();
    return &g_ucrt_wenviron;
}
char ***__cdecl ucrt_p___initenv(void)
{
    ucrt_initialize_narrow_environment();
    return &g_ucrt_initenv;
}
wchar_t ***__cdecl ucrt_p___winitenv(void)
{
    ucrt_initialize_wide_environment();
    return &g_ucrt_winitenv;
}

static wchar_t **env_clone_w(wchar_t **src)
{
    size_t count = 0;
    while (src[count]) {
        count++;
    }

    wchar_t **dst = (wchar_t **)ucrt_calloc(count + 1, sizeof(wchar_t *));
    if (!dst) {
        return NULL;
    }

    for (size_t i = 0; i < count; i++) {
        dst[i] = ucrt_wcsdup(src[i]);
        if (!dst[i]) {
            for (size_t j = 0; j < i; j++) {
                ucrt_free(dst[j]);
            }
            ucrt_free(dst);
            return NULL;
        }
    }
    dst[count] = NULL;
    return dst;
}

static char **env_clone_a(char **src)
{
    size_t count = 0;
    while (src[count]) {
        count++;
    }

    char **dst = (char **)ucrt_calloc(count + 1, sizeof(char *));
    if (!dst) {
        return NULL;
    }

    for (size_t i = 0; i < count; i++) {
        dst[i] = ucrt_strdup(src[i]);
        if (!dst[i]) {
            for (size_t j = 0; j < i; j++) {
                ucrt_free(dst[j]);
            }
            ucrt_free(dst);
            return NULL;
        }
    }
    dst[count] = NULL;
    return dst;
}

static void env_update_arrays_w(const wchar_t *name, const wchar_t *val)
{
    size_t nlen = ucrt_wcslen(name);
    AcquireSRWLockExclusive(&g_core_lock);

    if (g_ucrt_wenviron && g_ucrt_wenviron == g_ucrt_winitenv) {
        wchar_t **copy = env_clone_w(g_ucrt_wenviron);
        if (copy) {
            g_ucrt_wenviron = copy;
        }
    }

    if (g_ucrt_wenviron && g_ucrt_wenviron != g_ucrt_winitenv) {
        size_t count = 0, idx = (size_t)-1;
        while (g_ucrt_wenviron[count]) {
            const wchar_t *e = g_ucrt_wenviron[count];
            if (ucrt_wcsnicmp(e, name, nlen) == 0 && e[nlen] == L'=') {
                idx = count;
            }

            count++;
        }

        if (!val || !val[0]) {
            if (idx != (size_t)-1) {
                ucrt_free(g_ucrt_wenviron[idx]);
                for (size_t i = idx; i < count; i++) {
                    g_ucrt_wenviron[i] = g_ucrt_wenviron[i + 1];
                }
            }
        } else {
            size_t vlen = ucrt_wcslen(val);

            wchar_t *entry = (wchar_t *)ucrt_malloc((nlen + 1 + vlen + 1) * sizeof(wchar_t));
            if (entry) {
                ucrt_mcopy(entry, name, nlen * sizeof(wchar_t));
                entry[nlen] = L'=';
                ucrt_mcopy(entry + nlen + 1, val, (vlen + 1) * sizeof(wchar_t));

                if (idx != (size_t)-1) {
                    ucrt_free(g_ucrt_wenviron[idx]);
                    g_ucrt_wenviron[idx] = entry;
                } else {
                    wchar_t **ne =
                        (wchar_t **)ucrt_realloc(g_ucrt_wenviron, (count + 2) * sizeof(wchar_t *));
                    if (ne) {
                        g_ucrt_wenviron = ne;
                        g_ucrt_wenviron[count] = entry;
                        g_ucrt_wenviron[count + 1] = NULL;
                    } else {
                        ucrt_free(entry);
                    }
                }
            }
        }
    }

    if (g_ucrt_environ && g_ucrt_environ == g_ucrt_initenv) {
        char **copy = env_clone_a(g_ucrt_environ);
        if (copy) {
            g_ucrt_environ = copy;
        }
    }

    if (g_ucrt_environ && g_ucrt_environ != g_ucrt_initenv) {
        char *an = ucrt_w2a_alloc(name);
        char *av = (val && val[0]) ? ucrt_w2a_alloc(val) : NULL;

        if (an) {
            size_t anlen = ucrt_strlen(an);
            size_t count = 0, idx = (size_t)-1;
            while (g_ucrt_environ[count]) {
                const char *e = g_ucrt_environ[count];
                if (ucrt_strnicmp(e, an, anlen) == 0 && e[anlen] == '=') {
                    idx = count;
                }

                count++;
            }

            if (!av) {
                if (idx != (size_t)-1) {
                    ucrt_free(g_ucrt_environ[idx]);
                    for (size_t i = idx; i < count; i++) {
                        g_ucrt_environ[i] = g_ucrt_environ[i + 1];
                    }
                }
            } else {
                size_t avlen = ucrt_strlen(av);

                char *entry = (char *)ucrt_malloc(anlen + 1 + avlen + 1);
                if (entry) {
                    ucrt_mcopy(entry, an, anlen);
                    entry[anlen] = '=';
                    ucrt_mcopy(entry + anlen + 1, av, avlen + 1);

                    if (idx != (size_t)-1) {
                        ucrt_free(g_ucrt_environ[idx]);
                        g_ucrt_environ[idx] = entry;
                    } else {
                        char **ne =
                            (char **)ucrt_realloc(g_ucrt_environ, (count + 2) * sizeof(char *));
                        if (ne) {
                            g_ucrt_environ = ne;
                            g_ucrt_environ[count] = entry;
                            g_ucrt_environ[count + 1] = NULL;
                        } else {
                            ucrt_free(entry);
                        }
                    }
                }
            }

            ucrt_free(an);
        }

        if (av) {
            ucrt_free(av);
        }
    }

    ReleaseSRWLockExclusive(&g_core_lock);
}

static wchar_t *wgetenv_locked(const wchar_t *name)
{
    if (!name || !name[0] || !g_ucrt_wenviron) {
        return NULL;
    }

    size_t nlen = ucrt_wcslen(name);
    for (size_t i = 0; g_ucrt_wenviron[i]; i++) {
        wchar_t *e = g_ucrt_wenviron[i];
        if (ucrt_wcsnicmp(e, name, nlen) == 0 && e[nlen] == L'=') {
            return e + nlen + 1;
        }
    }
    return NULL;
}

static char *getenv_locked(const char *name)
{
    if (!name || !name[0] || !g_ucrt_environ) {
        return NULL;
    }

    size_t nlen = ucrt_strlen(name);
    for (size_t i = 0; g_ucrt_environ[i]; i++) {
        char *e = g_ucrt_environ[i];
        if (ucrt_strnicmp(e, name, nlen) == 0 && e[nlen] == '=') {
            return e + nlen + 1;
        }
    }
    return NULL;
}

wchar_t *__cdecl ucrt_wgetenv(const wchar_t *name)
{
    if (!name || !name[0]) {
        return NULL;
    }

    ucrt_initialize_wide_environment();
    AcquireSRWLockShared(&g_core_lock);
    wchar_t *res = wgetenv_locked(name);
    ReleaseSRWLockShared(&g_core_lock);
    return res;
}

char *__cdecl ucrt_getenv(const char *name)
{
    if (!name || !name[0]) {
        return NULL;
    }

    ucrt_initialize_narrow_environment();
    AcquireSRWLockShared(&g_core_lock);
    char *res = getenv_locked(name);
    ReleaseSRWLockShared(&g_core_lock);
    return res;
}

errno_t __cdecl ucrt_getenv_s(size_t *req_sz, char *buf, size_t buf_sz, const char *name)
{
    if (!req_sz || !name || (buf_sz > 0 && !buf)) {
        return U_EINVAL;
    }

    ucrt_initialize_narrow_environment();
    AcquireSRWLockShared(&g_core_lock);

    char *v = getenv_locked(name);
    if (!v) {
        ReleaseSRWLockShared(&g_core_lock);
        *req_sz = 0;

        if (buf && buf_sz > 0) {
            buf[0] = '\0';
        }

        return 0;
    }

    size_t need = ucrt_strlen(v) + 1;
    *req_sz = need;

    if (buf_sz == 0) {
        ReleaseSRWLockShared(&g_core_lock);
        return 0;
    }

    if (buf_sz < need) {
        ReleaseSRWLockShared(&g_core_lock);
        buf[0] = '\0';
        return U_ERANGE;
    }

    ucrt_mcopy(buf, v, need);
    ReleaseSRWLockShared(&g_core_lock);
    return 0;
}

errno_t __cdecl ucrt_wgetenv_s(size_t *req_sz, wchar_t *buf, size_t buf_sz, const wchar_t *name)
{
    if (!req_sz || !name || (buf_sz > 0 && !buf)) {
        return U_EINVAL;
    }

    ucrt_initialize_wide_environment();
    AcquireSRWLockShared(&g_core_lock);

    wchar_t *v = wgetenv_locked(name);
    if (!v) {
        ReleaseSRWLockShared(&g_core_lock);
        *req_sz = 0;

        if (buf && buf_sz > 0) {
            buf[0] = 0;
        }

        return 0;
    }

    size_t need = ucrt_wcslen(v) + 1;
    *req_sz = need;

    if (buf_sz == 0) {
        ReleaseSRWLockShared(&g_core_lock);
        return 0;
    }

    if (buf_sz < need) {
        ReleaseSRWLockShared(&g_core_lock);
        buf[0] = 0;
        return U_ERANGE;
    }

    ucrt_mcopy(buf, v, need * sizeof(wchar_t));
    ReleaseSRWLockShared(&g_core_lock);
    return 0;
}

errno_t __cdecl ucrt_dupenv_s(char **pbuf, size_t *plen, const char *name)
{
    if (!pbuf || !name) {
        return U_EINVAL;
    }

    *pbuf = NULL;

    if (plen) {
        *plen = 0;
    }

    ucrt_initialize_narrow_environment();
    AcquireSRWLockShared(&g_core_lock);

    char *v = getenv_locked(name);
    if (!v) {
        ReleaseSRWLockShared(&g_core_lock);
        return 0;
    }

    size_t n = ucrt_strlen(v) + 1;

    char *copy = (char *)ucrt_malloc(n);
    if (!copy) {
        ReleaseSRWLockShared(&g_core_lock);
        return U_ENOMEM;
    }

    ucrt_mcopy(copy, v, n);
    ReleaseSRWLockShared(&g_core_lock);
    *pbuf = copy;

    if (plen) {
        *plen = n;
    }

    return 0;
}

errno_t __cdecl ucrt_wdupenv_s(wchar_t **pbuf, size_t *plen, const wchar_t *name)
{
    if (!pbuf || !name) {
        return U_EINVAL;
    }

    *pbuf = NULL;

    if (plen) {
        *plen = 0;
    }

    ucrt_initialize_wide_environment();
    AcquireSRWLockShared(&g_core_lock);

    wchar_t *v = wgetenv_locked(name);
    if (!v) {
        ReleaseSRWLockShared(&g_core_lock);
        return 0;
    }

    size_t n = ucrt_wcslen(v) + 1;

    wchar_t *copy = (wchar_t *)ucrt_malloc(n * sizeof(wchar_t));
    if (!copy) {
        ReleaseSRWLockShared(&g_core_lock);
        return U_ENOMEM;
    }

    ucrt_mcopy(copy, v, n * sizeof(wchar_t));
    ReleaseSRWLockShared(&g_core_lock);
    *pbuf = copy;

    if (plen) {
        *plen = n;
    }

    return 0;
}

errno_t __cdecl ucrt_wputenv_s(const wchar_t *name, const wchar_t *value)
{
    if (!name || !name[0] || !value) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    ucrt_initialize_wide_environment();
    SetEnvironmentVariableW(name, value[0] ? value : NULL);
    env_update_arrays_w(name, value);
    return 0;
}

errno_t __cdecl ucrt_putenv_s(const char *name, const char *value)
{
    if (!name || !name[0] || !value) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    wchar_t *wn = ucrt_a2w_alloc(name);

    wchar_t *wv = ucrt_a2w_alloc(value);
    if (!wn || !wv) {
        if (wn) {
            ucrt_free(wn);
        }

        if (wv) {
            ucrt_free(wv);
        }

        *ucrt_errno_ptr() = U_ENOMEM;
        return U_ENOMEM;
    }

    errno_t r = ucrt_wputenv_s(wn, wv);
    ucrt_free(wn);
    ucrt_free(wv);
    return r;
}

int __cdecl ucrt_wputenv(const wchar_t *envstring)
{
    if (!envstring) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    const wchar_t *eq = wcschr(envstring, L'=');
    if (!eq || eq == envstring) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    size_t nlen = (size_t)(eq - envstring);

    wchar_t *name = (wchar_t *)ucrt_malloc((nlen + 1) * sizeof(wchar_t));
    if (!name) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    ucrt_mcopy(name, envstring, nlen * sizeof(wchar_t));
    name[nlen] = 0;
    errno_t r = ucrt_wputenv_s(name, eq + 1);
    ucrt_free(name);
    return r == 0 ? 0 : -1;
}

int __cdecl ucrt_putenv(const char *envstring)
{
    if (!envstring) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *ws = ucrt_a2w_alloc(envstring);
    if (!ws) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wputenv(ws);
    ucrt_free(ws);
    return r;
}

/* --------------------------------------------------- Process, threads, signals */

int __cdecl ucrt_getpid(void) { return (int)GetCurrentProcessId(); }

typedef struct _UCRT_THREAD_START {
    void *fn;
    void *arg;
    int is_ex;
    HANDLE hThread;
} UCRT_THREAD_START;

static DWORD WINAPI ucrt_thread_tramp(LPVOID param)
{
    UCRT_THREAD_START st = *(UCRT_THREAD_START *)param;
    ucrt_free(param);

    if (st.is_ex) {
        unsigned(__stdcall * fn)(void *) = (unsigned(__stdcall *)(void *))st.fn;
        return (DWORD)fn(st.arg);
    } else {
        UCRT_PTD *ptd = ucrt_get_ptd();
        ptd->thread_handle = st.hThread;
        void(__cdecl * fn)(void *) = (void(__cdecl *)(void *))st.fn;
        fn(st.arg);

        if (ptd->thread_handle) {
            HANDLE h = ptd->thread_handle;
            ptd->thread_handle = NULL;
            CloseHandle(h);
        }

        return 0;
    }
}

uintptr_t __cdecl ucrt_beginthreadex(void *security, unsigned int stack_size,
                                     unsigned int(__stdcall *start_addr)(void *), void *arglist,
                                     unsigned int initflag, unsigned int *thrdaddr)
{
    if (!start_addr) {
        *ucrt_errno_ptr() = U_EINVAL;
        return 0;
    }

    UCRT_THREAD_START *st = (UCRT_THREAD_START *)ucrt_malloc(sizeof(UCRT_THREAD_START));
    if (!st) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return 0;
    }

    st->fn = (void *)start_addr;
    st->arg = arglist;
    st->is_ex = 1;
    st->hThread = NULL;
    DWORD tid = 0;

    HANDLE h = CreateThread((LPSECURITY_ATTRIBUTES)security, stack_size, ucrt_thread_tramp, st,
                            initflag | CREATE_SUSPENDED, &tid);
    if (!h) {
        DWORD err = GetLastError();
        ucrt_free(st);
        ucrt_set_errno_from_win32(err);
        return 0;
    }

    if (thrdaddr) {
        *thrdaddr = (unsigned int)tid;
    }

    if (!(initflag & CREATE_SUSPENDED)) {
        if (ResumeThread(h) == (DWORD)-1) {
            DWORD err = GetLastError();
            TerminateThread(h, 0);
            CloseHandle(h);
            ucrt_free(st);
            ucrt_set_errno_from_win32(err);
            return 0;
        }
    }

    return (uintptr_t)h;
}

void __cdecl ucrt_endthreadex(unsigned int retval) { ExitThread((DWORD)retval); }

uintptr_t __cdecl ucrt_beginthread(void(__cdecl *start_addr)(void *), unsigned int stack_size,
                                   void *arglist)
{
    if (!start_addr) {
        *ucrt_errno_ptr() = U_EINVAL;
        return (uintptr_t)-1;
    }

    UCRT_THREAD_START *st = (UCRT_THREAD_START *)ucrt_malloc(sizeof(UCRT_THREAD_START));
    if (!st) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return (uintptr_t)-1;
    }

    st->fn = (void *)start_addr;
    st->arg = arglist;
    st->is_ex = 0;
    st->hThread = NULL;
    DWORD tid = 0;

    HANDLE h = CreateThread(NULL, stack_size, ucrt_thread_tramp, st, CREATE_SUSPENDED, &tid);
    if (!h) {
        DWORD err = GetLastError();
        ucrt_free(st);
        ucrt_set_errno_from_win32(err);
        return (uintptr_t)-1;
    }

    st->hThread = h;

    if (ResumeThread(h) == (DWORD)-1) {
        DWORD err = GetLastError();
        TerminateThread(h, 0);
        CloseHandle(h);
        ucrt_free(st);
        ucrt_set_errno_from_win32(err);
        return (uintptr_t)-1;
    }

    return (uintptr_t)h;
}

void __cdecl ucrt_endthread(void)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    if (ptd->thread_handle) {
        HANDLE h = ptd->thread_handle;
        ptd->thread_handle = NULL;
        CloseHandle(h);
    }

    ExitThread(0);
}

ucrt_sig_handler_t __cdecl ucrt_signal(int sig, ucrt_sig_handler_t func)
{
    if (sig < 0 || sig >= 24) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_SIG_ERR;
    }

    if (func == U_SIG_GET) {
        return (ucrt_sig_handler_t)InterlockedCompareExchangePointer(
            (PVOID volatile *)&g_sig_handlers[sig], NULL, NULL);
    }

    return (ucrt_sig_handler_t)InterlockedExchangePointer((PVOID volatile *)&g_sig_handlers[sig],
                                                          (PVOID)func);
}

int __cdecl ucrt_raise(int sig)
{
    if (sig < 0 || sig >= 24) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_sig_handler_t h = (ucrt_sig_handler_t)InterlockedCompareExchangePointer(
        (PVOID volatile *)&g_sig_handlers[sig], NULL, NULL);
    if (h == U_SIG_IGN) {
        return 0;
    }

    if (h) {
        InterlockedCompareExchangePointer((PVOID volatile *)&g_sig_handlers[sig], NULL, (PVOID)h);
        h(sig);
        return 0;
    }

    if (sig == U_SIGABRT || sig == U_SIGTERM || sig == U_SIGINT) {
        TerminateProcess(GetCurrentProcess(), 3);
    }

    return 0;
}

static wchar_t *ucrt_resolve_path_w(const wchar_t *cmd)
{
    if (!cmd || !cmd[0]) {
        return NULL;
    }

    DWORD need = SearchPathW(NULL, cmd, L".exe", 0, NULL, NULL);
    if (need == 0) {
        need = SearchPathW(NULL, cmd, NULL, 0, NULL, NULL);
    }

    if (need == 0) {
        return NULL;
    }

    wchar_t *buf = (wchar_t *)ucrt_malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (!buf) {
        return NULL;
    }

    DWORD got = SearchPathW(NULL, cmd, L".exe", need + 1, buf, NULL);
    if (got == 0 || got > need) {
        got = SearchPathW(NULL, cmd, NULL, need + 1, buf, NULL);
    }

    if (got == 0 || got > need) {
        ucrt_free(buf);
        return NULL;
    }

    return buf;
}

static intptr_t ucrt_spawn_common_w(int mode, const wchar_t *cmd, const wchar_t *const *argv,
                                    int search_path)
{
    /* Build simple quoted command line from argv */
    size_t cap = 512;

    wchar_t *line = (wchar_t *)ucrt_malloc(cap * sizeof(wchar_t));
    if (!line) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    size_t pos = 0;
    for (int i = 0; argv && argv[i]; i++) {
        const wchar_t *a = argv[i];

        size_t alen = ucrt_wcslen(a);
        if (pos + alen + 8 >= cap) {
            cap = (pos + alen + 8) * 2;

            wchar_t *nl = (wchar_t *)ucrt_realloc(line, cap * sizeof(wchar_t));
            if (!nl) {
                ucrt_free(line);
                *ucrt_errno_ptr() = U_ENOMEM;
                return -1;
            }

            line = nl;
        }

        if (i > 0) {
            line[pos++] = L' ';
        }

        int need_q = (alen == 0 || wcschr(a, L' ') != NULL || wcschr(a, L'\t') != NULL);
        if (need_q) {
            line[pos++] = L'"';
        }

        ucrt_mcopy(line + pos, a, alen * sizeof(wchar_t));
        pos += alen;

        if (need_q) {
            line[pos++] = L'"';
        }
    }
    line[pos] = 0;

    wchar_t *resolved = NULL;
    const wchar_t *app_name = cmd;

    if (search_path) {
        resolved = ucrt_resolve_path_w(cmd);
        app_name = resolved;
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ucrt_mzero(&si, sizeof(si));
    ucrt_mzero(&pi, sizeof(pi));
    si.cb = sizeof(si);
    BOOL ok = CreateProcessW(app_name, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    DWORD err = ok ? 0 : GetLastError();

    if (resolved) {
        ucrt_free(resolved);
    }

    ucrt_free(line);

    if (!ok) {
        ucrt_set_errno_from_win32(err);
        return -1;
    }

    CloseHandle(pi.hThread);

    if (mode == _P_WAIT) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD ec = 0;
        GetExitCodeProcess(pi.hProcess, &ec);
        CloseHandle(pi.hProcess);
        return (intptr_t)(int)ec;
    }

    if (mode == _P_OVERLAY) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD ec = 0;
        GetExitCodeProcess(pi.hProcess, &ec);
        CloseHandle(pi.hProcess);
        ucrt__exit((int)ec);
    }

    return (intptr_t)pi.hProcess;
}

int __cdecl ucrt_wsystem(const wchar_t *cmd)
{
    if (!cmd) {
        return 1;
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ucrt_mzero(&si, sizeof(si));
    ucrt_mzero(&pi, sizeof(pi));
    si.cb = sizeof(si);

    wchar_t *copy = ucrt_wcsdup(cmd);
    if (!copy) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    BOOL ok = CreateProcessW(NULL, copy, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    DWORD err = ok ? 0 : GetLastError();
    ucrt_free(copy);

    if (!ok) {
        ucrt_set_errno_from_win32(err);
        return -1;
    }

    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD ec = 0;
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hProcess);
    return (int)ec;
}

int __cdecl ucrt_system(const char *cmd)
{
    if (!cmd) {
        return 1;
    }

    wchar_t *wc = ucrt_a2w_alloc(cmd);
    if (!wc) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wsystem(wc);
    ucrt_free(wc);
    return r;
}

intptr_t __cdecl ucrt_cwait(int *termstat, intptr_t proc_handle, int action)
{
    (void)action;

    HANDLE h = (HANDLE)proc_handle;
    if (!h || h == INVALID_HANDLE_VALUE) {
        *ucrt_errno_ptr() = U_ECHILD;
        return -1;
    }

    WaitForSingleObject(h, INFINITE);
    DWORD ec = 0;
    GetExitCodeProcess(h, &ec);
    CloseHandle(h);

    if (termstat) {
        *termstat = (int)ec;
    }

    return proc_handle;
}

intptr_t __cdecl ucrt_wspawnv(int mode, const wchar_t *cmd, const wchar_t *const *argv)
{
    return ucrt_spawn_common_w(mode, cmd, argv, 0);
}
intptr_t __cdecl ucrt_wspawnve(int mode, const wchar_t *cmd, const wchar_t *const *argv,
                               const wchar_t *const *envp)
{
    (void)envp;
    return ucrt_spawn_common_w(mode, cmd, argv, 0);
}
intptr_t __cdecl ucrt_wspawnvp(int mode, const wchar_t *cmd, const wchar_t *const *argv)
{
    const wchar_t *fallback[2] = {cmd, NULL};
    return ucrt_spawn_common_w(mode, cmd, argv ? argv : fallback, 1);
}
intptr_t __cdecl ucrt_wexecv(const wchar_t *cmd, const wchar_t *const *argv)
{
    return ucrt_spawn_common_w(_P_OVERLAY, cmd, argv, 0);
}
intptr_t __cdecl ucrt_wexecve(const wchar_t *cmd, const wchar_t *const *argv,
                              const wchar_t *const *envp)
{
    (void)envp;
    return ucrt_spawn_common_w(_P_OVERLAY, cmd, argv, 0);
}

static intptr_t ucrt_spawn_narrow(int mode, const char *cmd, const char *const *argv,
                                  int search_path)
{
    const char *fallback[2] = {cmd, NULL};
    const char *const *eff_argv = argv ? argv : (cmd ? fallback : NULL);
    wchar_t *wcmd = cmd ? ucrt_a2w_alloc(cmd) : NULL;
    size_t cnt = 0;
    while (eff_argv && eff_argv[cnt]) {
        cnt++;
    }

    wchar_t **wav = (wchar_t **)ucrt_calloc(cnt + 1, sizeof(wchar_t *));
    if (!wav) {
        if (wcmd) {
            ucrt_free(wcmd);
        }

        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    for (size_t i = 0; i < cnt; i++) {
        wav[i] = ucrt_a2w_alloc(eff_argv[i]);
    }
    intptr_t r = ucrt_spawn_common_w(mode, wcmd, (const wchar_t *const *)wav, search_path);
    for (size_t i = 0; i < cnt; i++) {
        if (wav[i]) {
            ucrt_free(wav[i]);
        }
    }
    ucrt_free(wav);

    if (wcmd) {
        ucrt_free(wcmd);
    }

    return r;
}

intptr_t __cdecl ucrt_spawnv(int mode, const char *cmd, const char *const *argv)
{
    return ucrt_spawn_narrow(mode, cmd, argv, 0);
}
intptr_t __cdecl ucrt_spawnvp(int mode, const char *cmd, const char *const *argv)
{
    return ucrt_spawn_narrow(mode, cmd, argv, 1);
}
intptr_t __cdecl ucrt_spawnve(int mode, const char *cmd, const char *const *argv,
                              const char *const *envp)
{
    (void)envp;
    return ucrt_spawn_narrow(mode, cmd, argv, 0);
}
intptr_t __cdecl ucrt_execv(const char *cmd, const char *const *argv)
{
    return ucrt_spawn_narrow(_P_OVERLAY, cmd, argv, 0);
}
intptr_t __cdecl ucrt_execvp(const char *cmd, const char *const *argv)
{
    return ucrt_spawn_narrow(_P_OVERLAY, cmd, argv, 1);
}
intptr_t __cdecl ucrt_execl(const char *cmd, const char *arg0, ...)
{
    const char *av[64];
    int n = 0;
    av[n++] = arg0;

    if (arg0) {
        va_list ap;
        va_start(ap, arg0);
        while (n < 63) {
            const char *a = va_arg(ap, const char *);
            av[n++] = a;

            if (!a) {
                break;
            }
        }
        va_end(ap);
    }

    av[n] = NULL;
    return ucrt_spawn_narrow(_P_OVERLAY, cmd, av, 0);
}
intptr_t __cdecl ucrt_execlp(const char *cmd, const char *arg0, ...)
{
    const char *av[64];
    int n = 0;
    av[n++] = arg0;

    if (arg0) {
        va_list ap;
        va_start(ap, arg0);
        while (n < 63) {
            const char *a = va_arg(ap, const char *);
            av[n++] = a;

            if (!a) {
                break;
            }
        }
        va_end(ap);
    }

    av[n] = NULL;
    return ucrt_spawn_narrow(_P_OVERLAY, cmd, av, 1);
}

/* --------------------------------------------------- qsort, qsort_s, bsearch, rand, div, abs, swab
 */

static void swap_bytes(unsigned char *a, unsigned char *b, size_t sz)
{
    if (a == b) {
        return;
    }

    while (sz >= 8) {
        uint64_t t;
        ucrt_mcopy(&t, a, 8);
        ucrt_mcopy(a, b, 8);
        ucrt_mcopy(b, &t, 8);
        a += 8;
        b += 8;
        sz -= 8;
    }
    while (sz--) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

/* Heapsort: O(N log N) worst-case, O(1) stack space, never overflows stack! */
static void heapsort_impl(unsigned char *base, size_t n, size_t sz,
                          int(__cdecl *cmp_noctx)(const void *, const void *),
                          int(__cdecl *cmp_ctx)(void *, const void *, const void *), void *ctx)
{
    if (n < 2 || sz == 0) {
        return;
    }

    /* Build max-heap */
    for (size_t start = n / 2; start > 0; start--) {
        size_t root = start - 1;
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= n) {
                break;
            }

            if (child + 1 < n) {
                int c = cmp_ctx ? cmp_ctx(ctx, base + child * sz, base + (child + 1) * sz)
                                : cmp_noctx(base + child * sz, base + (child + 1) * sz);
                if (c < 0) {
                    child++;
                }
            }

            int c = cmp_ctx ? cmp_ctx(ctx, base + root * sz, base + child * sz)
                            : cmp_noctx(base + root * sz, base + child * sz);
            if (c < 0) {
                swap_bytes(base + root * sz, base + child * sz, sz);
                root = child;
            } else {
                break;
            }
        }
    }

    /* Extract max repeatedly */
    for (size_t end = n - 1; end > 0; end--) {
        swap_bytes(base, base + end * sz, sz);
        size_t root = 0;
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= end) {
                break;
            }

            if (child + 1 < end) {
                int c = cmp_ctx ? cmp_ctx(ctx, base + child * sz, base + (child + 1) * sz)
                                : cmp_noctx(base + child * sz, base + (child + 1) * sz);
                if (c < 0) {
                    child++;
                }
            }

            int c = cmp_ctx ? cmp_ctx(ctx, base + root * sz, base + child * sz)
                            : cmp_noctx(base + root * sz, base + child * sz);
            if (c < 0) {
                swap_bytes(base + root * sz, base + child * sz, sz);
                root = child;
            } else {
                break;
            }
        }
    }
}

void __cdecl ucrt_qsort(void *base, size_t num, size_t sz,
                        int(__cdecl *cmp)(const void *, const void *))
{
    if (!base || !cmp) {
        return;
    }

    heapsort_impl((unsigned char *)base, num, sz, cmp, NULL, NULL);
}

void __cdecl ucrt_qsort_s(void *base, size_t num, size_t sz,
                          int(__cdecl *cmp)(void *, const void *, const void *), void *ctx)
{
    if (!base || !cmp) {
        return;
    }

    heapsort_impl((unsigned char *)base, num, sz, NULL, cmp, ctx);
}

void *__cdecl ucrt_bsearch(const void *key, const void *base, size_t num, size_t sz,
                           int(__cdecl *cmp)(const void *, const void *))
{
    if (!base || !cmp || sz == 0) {
        return NULL;
    }

    size_t lo = 0, hi = num;
    const unsigned char *p = (const unsigned char *)base;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const void *elem = p + mid * sz;

        int c = cmp(key, elem);
        if (c == 0) {
            return (void *)elem;
        }

        if (c < 0) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return NULL;
}

void __cdecl ucrt_srand(unsigned int seed) { ucrt_get_ptd()->rand_seed = seed; }

int __cdecl ucrt_rand(void)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    ptd->rand_seed = ptd->rand_seed * 214013u + 2531011u;
    return (int)((ptd->rand_seed >> 16) & UCRT_RAND_MAX);
}

errno_t __cdecl ucrt_rand_s(unsigned int *out)
{
    if (!out) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    typedef BOOL(WINAPI * pfn_prng)(PBYTE, SIZE_T);
    static pfn_prng s_prng = NULL;

    static volatile LONG s_prng_state = 0;
    if (InterlockedCompareExchange(&s_prng_state, 2, 2) != 2) {
        if (InterlockedCompareExchange(&s_prng_state, 1, 0) == 0) {
            HMODULE h = LoadLibraryA("bcryptprimitives.dll");
            if (h) {
                s_prng = (pfn_prng)GetProcAddress(h, "ProcessPrng");
            }

            InterlockedExchange(&s_prng_state, 2);
        } else {
            while (InterlockedCompareExchange(&s_prng_state, 2, 2) != 2) {
                Sleep(0);
            }
        }
    }

    if (!s_prng) {
        *out = 0;
        *ucrt_errno_ptr() = U_ENOSYS;
        return U_ENOSYS;
    }

    if (!s_prng((PBYTE)out, sizeof(*out))) {
        *out = 0;
        *ucrt_errno_ptr() = U_EIO;
        return U_EIO;
    }

    return 0;
}

UCRT_DIV_T __cdecl ucrt_div(int numer, int denom)
{
    UCRT_DIV_T r;
    r.quot = numer / denom;
    r.rem = numer % denom;
    return r;
}

UCRT_LDIV_T __cdecl ucrt_ldiv(long numer, long denom)
{
    UCRT_LDIV_T r;
    r.quot = numer / denom;
    r.rem = numer % denom;
    return r;
}

int __cdecl ucrt_abs(int x) { return x < 0 ? -x : x; }
long __cdecl ucrt_labs(long x) { return x < 0 ? -x : x; }

void __cdecl ucrt_swab(char *src, char *dst, int nbytes)
{
    if (!src || !dst || nbytes <= 0) {
        return;
    }

    for (int i = 0; i + 1 < nbytes; i += 2) {
        char a = src[i], b = src[i + 1];
        dst[i] = b;
        dst[i + 1] = a;
    }
}

/* --------------------------------------------------- DllMain */

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;

    if (reason == DLL_PROCESS_ATTACH) {
        ucrt_ensure_fls();
        ucrt_math_init();
        ucrt_time_init();
        ucrt_io_init();
        ucrt_stdio_init();
        ucrt_ensure_cmdlines();
        ucrt_initialize_wide_environment();
        ucrt_initialize_narrow_environment();
    } else if (reason == DLL_PROCESS_DETACH) {
        if (reserved == NULL) {
            ucrt_cexit();

            if (g_ucrt_fls != FLS_OUT_OF_INDEXES) {
                FlsFree(g_ucrt_fls);
                g_ucrt_fls = FLS_OUT_OF_INDEXES;
            }
        }
    }

    return TRUE;
}

/* ucrt_int.h -- Internal ABI contract for PetraOS ucrtbase.dll.
 * Compiled with /nodefaultlib, linking ONLY kernel32.lib + vcruntime140.lib.
 *
 * All struct layouts match the documented Windows x64 UCRT / MSVCRT ABI.
 * Do NOT include MSVC CRT headers (<stdio.h>, <stdlib.h>, <math.h>, etc.) in
 * ucrt_*.c files so compiler intrinsics and CRT macro redefinitions never clash.
 */
#pragma once

#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;
#include <ntstatus.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <limits.h>
#include <intrin.h>

#ifdef _M_IX86
static __forceinline unsigned char _BitScanReverse64(unsigned long *index, uint64_t mask)
{
    uint32_t hi = (uint32_t)(mask >> 32);
    if (hi) {
        unsigned long i = 0;
        _BitScanReverse(&i, hi);
        *index = i + 32u;
        return 1;
    }
    uint32_t lo = (uint32_t)mask;
    if (lo) {
        _BitScanReverse(index, lo);
        return 1;
    }
    return 0;
}

static __forceinline unsigned char _BitScanForward64(unsigned long *index, uint64_t mask)
{
    uint32_t lo = (uint32_t)mask;
    if (lo) {
        _BitScanForward(index, lo);
        return 1;
    }
    uint32_t hi = (uint32_t)(mask >> 32);
    if (hi) {
        unsigned long i = 0;
        _BitScanForward(&i, hi);
        *index = i + 32u;
        return 1;
    }
    return 0;
}

static __forceinline uint64_t _umul128(uint64_t a, uint64_t b, uint64_t *hi_out)
{
    uint64_t a_lo = (uint32_t)a, a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b, b_hi = b >> 32;
    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;
    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    if (hi_out)
        *hi_out = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    return (p0 & 0xFFFFFFFFULL) | (mid << 32);
}
#endif

#pragma warning(disable: 4100 4146 4244 4267 4273)

/* --------------------------------------------------- Basic types & constants */

typedef int       errno_t;
typedef int64_t   ucrt_time64_t;
typedef int32_t   ucrt_time32_t;
typedef int64_t   ucrt_fpos_t;
typedef uint16_t  ucrt_wint_t;
typedef uint16_t  ucrt_wctype_t;
typedef int32_t   ucrt_clock_t;
typedef void (__cdecl *ucrt_sig_handler_t)(int);

/* Signal numbers & handlers (<signal.h>) */
#define U_SIGINT        2
#define U_SIGTERM       15
#define U_SIGABRT       22
#define U_SIG_ERR       ((ucrt_sig_handler_t)(intptr_t)-1)
#define U_SIG_IGN       ((ucrt_sig_handler_t)1)
#define U_SIG_GET       ((ucrt_sig_handler_t)2)

/* timespec_get base (<time.h>) */
#define U_TIME_UTC      1

#define UCRT_EOF       (-1)
#define UCRT_WEOF      ((ucrt_wint_t)0xFFFFu)
#define UCRT_BUFSIZ    4096
#define UCRT_MAX_FILES 512
#define UCRT_MAX_FDS   2048
#define UCRT_PATH_MAX  260
#define UCRT_RAND_MAX  0x7FFF

/* Standard POSIX file descriptor numbers */
#ifndef STDIN_FILENO
#define STDIN_FILENO    0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO   1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO   2
#endif

/* Process spawn modes (<process.h>) */
#ifndef _P_WAIT
#define _P_WAIT         0
#endif
#ifndef _P_OVERLAY
#define _P_OVERLAY      2
#endif

/* Minimum _setmaxstdio stream count (<stdio.h>) */
#ifndef _IOB_ENTRIES
#define _IOB_ENTRIES    20
#endif

/* Path component limits (<stdlib.h>) */
#ifndef _MAX_DRIVE
#define _MAX_DRIVE      3
#endif
#ifndef _MAX_DIR
#define _MAX_DIR        256
#endif
#ifndef _MAX_FNAME
#define _MAX_FNAME      256
#endif
#ifndef _MAX_EXT
#define _MAX_EXT        256
#endif

/* Multibyte codepage selectors (<mbctype.h>) */
#ifndef _MB_CP_SBCS
#define _MB_CP_SBCS     0
#endif
#ifndef _MB_CP_OEM
#define _MB_CP_OEM      (-2)
#endif
#ifndef _MB_CP_ANSI
#define _MB_CP_ANSI     (-3)
#endif
#ifndef _MB_CP_LOCALE
#define _MB_CP_LOCALE   (-4)
#endif

/* Thread locale modes (<locale.h>) */
#ifndef _ENABLE_PER_THREAD_LOCALE
#define _ENABLE_PER_THREAD_LOCALE   1
#endif
#ifndef _DISABLE_PER_THREAD_LOCALE
#define _DISABLE_PER_THREAD_LOCALE  2
#endif

/* IEEE-754 decimal exponent limits (<float.h>) */
#ifndef FLT_MAX_10_EXP
#define FLT_MAX_10_EXP  38
#endif
#ifndef DBL_MAX_10_EXP
#define DBL_MAX_10_EXP  308
#endif

/* 1601-01-01 to 1970-01-01 offset in 100 ns FILETIME ticks */
#define UCRT_EPOCH_DIFF_100NS  116444736000000000ULL

/* Standard errno values (Windows UCRT ABI) */
#define U_EPERM         1
#define U_ENOENT        2
#define U_ESRCH         3
#define U_EINTR         4
#define U_EIO           5
#define U_ENXIO         6
#define U_E2BIG         7
#define U_ENOEXEC       8
#define U_EBADF         9
#define U_ECHILD        10
#define U_EAGAIN        11
#define U_ENOMEM        12
#define U_EACCES        13
#define U_EFAULT        14
#define U_EBUSY         16
#define U_EEXIST        17
#define U_EXDEV         18
#define U_ENODEV        19
#define U_ENOTDIR       20
#define U_EISDIR        21
#define U_EINVAL        22
#define U_ENFILE        23
#define U_EMFILE        24
#define U_ENOTTY        25
#define U_EFBIG         27
#define U_ENOSPC        28
#define U_ESPIPE        29
#define U_EROFS         30
#define U_EMLINK        31
#define U_EPIPE         32
#define U_EDOM          33
#define U_ERANGE        34
#define U_EDEADLK       36
#define U_ENAMETOOLONG  38
#define U_ENOLCK        39
#define U_ENOSYS        40
#define U_ENOTEMPTY     41
#define U_EILSEQ        42
#define U_STRUNCATE     80
#define U_EOVERFLOW     132

/* Seek origins */
#define U_SEEK_SET 0
#define U_SEEK_CUR 1
#define U_SEEK_END 2

/* Buffering modes */
#define U_IOFBF 0x0000
#define U_IONBF 0x0004
#define U_IOLBF 0x0040

/* Low-level open flags (Windows <fcntl.h>) */
#define U_O_RDONLY      0x0000
#define U_O_WRONLY      0x0001
#define U_O_RDWR        0x0002
#ifndef _O_ACCMODE
#define _O_ACCMODE      3
#endif
#define U_O_APPEND      0x0008
#define U_O_CREAT       0x0100
#define U_O_TRUNC       0x0200
#define U_O_EXCL        0x0400
#define U_O_TEXT        0x4000
#define U_O_BINARY      0x8000
#define U_O_WTEXT       0x10000
#define U_O_U16TEXT     0x20000
#define U_O_U8TEXT      0x40000
#define U_O_NOINHERIT   0x0080
#define U_O_TEMPORARY   0x0040

/* Share flags (<share.h>) */
#define U_SH_COMPAT     0x00
#define U_SH_DENYRW     0x10
#define U_SH_DENYWR     0x20
#define U_SH_DENYRD     0x30
#define U_SH_DENYNO     0x40

/* Stat mode bits (<sys/stat.h>) */
#define U_S_IFMT        0170000
#define U_S_IFDIR       0040000
#define U_S_IFCHR       0020000
#define U_S_IFIFO       0010000
#define U_S_IFREG       0100000
#define U_S_IREAD       0000400
#define U_S_IWRITE      0000200
#define U_S_IEXEC       0000100

/* Find attributes */
#define U_A_NORMAL      0x00
#define U_A_RDONLY      0x01
#define U_A_HIDDEN      0x02
#define U_A_SYSTEM      0x04
#define U_A_SUBDIR      0x10
#define U_A_ARCH        0x20

/* ctype bitmask constants (Windows UCRT/MSVCRT ABI) */
#define U_CT_UPPER      0x0001u
#define U_CT_LOWER      0x0002u
#define U_CT_DIGIT      0x0004u
#define U_CT_SPACE      0x0008u
#define U_CT_PUNCT      0x0010u
#define U_CT_CONTROL    0x0020u
#define U_CT_BLANK      0x0040u
#define U_CT_HEX        0x0080u
#define U_CT_ALPHA      0x0103u
#define U_CT_LEADBYTE   0x8000u

/* UCRT __stdio_common_* printf option flags */
#define U_PF_LEGACY_VSPRINTF_NULL_TERM   0x0001ULL
#define U_PF_STANDARD_SNPRINTF           0x0002ULL
#define U_PF_LEGACY_WIDE_SPECIFIERS      0x0004ULL
#define U_PF_LEGACY_MSVCRT_COMPAT        0x0008ULL
#define U_PF_LEGACY_THREE_DIGIT_EXPONENT 0x0010ULL
#define U_PF_STANDARD_ROUNDING           0x0020ULL

/* UCRT __stdio_common_* scanf option flags */
#define U_SF_SECURE_CRT                  0x0001ULL
#define U_SF_LEGACY_WIDE_SPECIFIERS      0x0002ULL
#define U_SF_LEGACY_MSVCRT_COMPAT        0x0004ULL

/* Classic 48-byte FILE struct (shared directly between ucrtbase.dll & msvcrt.dll!) */
#define U_IOREAD    0x0001
#define U_IOWRT     0x0002
#define U_IONBF_F   0x0004
#define U_IOMYBUF   0x0008
#define U_IOEOF     0x0010
#define U_IOERR     0x0020
#define U_IOSTRG    0x0040
#define U_IORW      0x0080

typedef struct _UCRT_FILE {
    char *_ptr;
    int   _cnt;
    char *_base;
    int   _flag;
    int   _file;
    int   _charbuf;
    int   _bufsiz;
    char *_tmpfname;
} UCRT_FILE;

#ifndef _M_IX86
typedef char ucrt_file_size_check[sizeof(UCRT_FILE) == 48 ? 1 : -1];
#else
typedef char ucrt_file_size_check[sizeof(UCRT_FILE) == 32 ? 1 : -1];
#endif

typedef struct _UCRT_FILE_EXT {
    CRITICAL_SECTION lock;
    int              in_use;
    int              lock_init;
    int              buf_mode;     /* U_IOFBF / U_IOLBF / U_IONBF */
    int              dirty_write;  /* buffer holds unflushed write bytes */
    int              unget_ch;     /* -1 or pushed-back byte */
    int              unget_wch;    /* -1 or pushed-back wchar */
    HANDLE           proc_handle;  /* for _popen / _pclose */
} UCRT_FILE_EXT;

/* Exact Windows x64 ABI structs */
typedef struct _UCRT_STAT64 {
    uint32_t      st_dev;
    uint16_t      st_ino;
    uint16_t      st_mode;
    int16_t       st_nlink;
    int16_t       st_uid;
    int16_t       st_gid;
    uint32_t      st_rdev;
    int64_t       st_size;
    ucrt_time64_t st_atime;
    ucrt_time64_t st_mtime;
    ucrt_time64_t st_ctime;
} UCRT_STAT64;
typedef char ucrt_stat64_check[sizeof(UCRT_STAT64) == 56 ? 1 : -1];

typedef struct _UCRT_STAT64I32 {
    uint32_t      st_dev;
    uint16_t      st_ino;
    uint16_t      st_mode;
    int16_t       st_nlink;
    int16_t       st_uid;
    int16_t       st_gid;
    uint32_t      st_rdev;
    int32_t       st_size;
    ucrt_time64_t st_atime;
    ucrt_time64_t st_mtime;
    ucrt_time64_t st_ctime;
} UCRT_STAT64I32;
typedef char ucrt_stat64i32_check[sizeof(UCRT_STAT64I32) == 48 ? 1 : -1];

typedef struct _UCRT_FINDDATA64_A {
    uint32_t      attrib;
    ucrt_time64_t time_create;
    ucrt_time64_t time_access;
    ucrt_time64_t time_write;
    int64_t       size;
    char          name[260];
} UCRT_FINDDATA64_A;
typedef char ucrt_find64a_check[sizeof(UCRT_FINDDATA64_A) == 304 ? 1 : -1];

typedef struct _UCRT_FINDDATA64I32_A {
    uint32_t      attrib;
    ucrt_time64_t time_create;
    ucrt_time64_t time_access;
    ucrt_time64_t time_write;
    uint32_t      size;
    char          name[260];
} UCRT_FINDDATA64I32_A;
typedef char ucrt_find64i32a_check[sizeof(UCRT_FINDDATA64I32_A) == 296 ? 1 : -1];

typedef struct _UCRT_FINDDATA64_W {
    uint32_t      attrib;
    ucrt_time64_t time_create;
    ucrt_time64_t time_access;
    ucrt_time64_t time_write;
    int64_t       size;
    wchar_t       name[260];
} UCRT_FINDDATA64_W;
typedef char ucrt_find64w_check[sizeof(UCRT_FINDDATA64_W) == 560 ? 1 : -1];

typedef struct _UCRT_FINDDATA64I32_W {
    uint32_t      attrib;
    ucrt_time64_t time_create;
    ucrt_time64_t time_access;
    ucrt_time64_t time_write;
    uint32_t      size;
    wchar_t       name[260];
} UCRT_FINDDATA64I32_W;
typedef char ucrt_find64i32w_check[sizeof(UCRT_FINDDATA64I32_W) == 560 ? 1 : -1];

typedef struct _UCRT_TM {
    int tm_sec;
    int tm_min;
    int tm_hour;
    int tm_mday;
    int tm_mon;
    int tm_year;
    int tm_wday;
    int tm_yday;
    int tm_isdst;
} UCRT_TM;
typedef char ucrt_tm_check[sizeof(UCRT_TM) == 36 ? 1 : -1];

typedef struct _UCRT_LCONV {
    char    *decimal_point;
    char    *thousands_sep;
    char    *grouping;
    char    *int_curr_symbol;
    char    *currency_symbol;
    char    *mon_decimal_point;
    char    *mon_thousands_sep;
    char    *mon_grouping;
    char    *positive_sign;
    char    *negative_sign;
    char     int_frac_digits;
    char     frac_digits;
    char     p_cs_precedes;
    char     p_sep_by_space;
    char     n_cs_precedes;
    char     n_sep_by_space;
    char     p_sign_posn;
    char     n_sign_posn;
    wchar_t *_W_decimal_point;
    wchar_t *_W_thousands_sep;
    wchar_t *_W_int_curr_symbol;
    wchar_t *_W_currency_symbol;
    wchar_t *_W_mon_decimal_point;
    wchar_t *_W_mon_thousands_sep;
    wchar_t *_W_positive_sign;
    wchar_t *_W_negative_sign;
} UCRT_LCONV;
#ifndef _M_IX86
typedef char ucrt_lconv_check[sizeof(UCRT_LCONV) == 152 ? 1 : -1];
#endif

typedef int (__cdecl *ucrt_onexit_t)(void);
typedef struct _UCRT_ONEXIT_TABLE {
    ucrt_onexit_t *_first;
    ucrt_onexit_t *_last;
    ucrt_onexit_t *_end;
} UCRT_ONEXIT_TABLE;
typedef char ucrt_onexit_check[sizeof(UCRT_ONEXIT_TABLE) == 3 * sizeof(void *) ? 1 : -1];

typedef struct _UCRT_TIMESPEC64 {
    ucrt_time64_t tv_sec;
    long          tv_nsec;
} UCRT_TIMESPEC64;

typedef struct _UCRT_TIMESPEC32 {
    ucrt_time32_t tv_sec;
    long          tv_nsec;
} UCRT_TIMESPEC32;

typedef struct _UCRT_TIMEB64 {
    ucrt_time64_t time;
    uint16_t      millitm;
    int16_t       timezone;
    int16_t       dstflag;
} UCRT_TIMEB64;

typedef struct _UCRT_UTIMBUF64 {
    ucrt_time64_t actime;
    ucrt_time64_t modtime;
} UCRT_UTIMBUF64;

typedef struct _UCRT_DIV_T { int quot; int rem; } UCRT_DIV_T;
typedef struct _UCRT_LDIV_T { long quot; long rem; } UCRT_LDIV_T;
typedef struct _UCRT_LOCALE_T { void *locinfo; void *mbcinfo; } UCRT_LOCALE_T;
typedef uint32_t ucrt_mbstate_t;

/* Per-thread data (UCRT_PTD) */
typedef struct _UCRT_PTD {
    struct _UCRT_PTD *free_next;
    int               errno_val;
    unsigned long     doserrno_val;
    uint32_t          rand_seed;
    char             *strtok_ctx;
    wchar_t          *wcstok_ctx;
    UCRT_TM           gmtime_buf;
    UCRT_TM           localtime_buf;
    char              ctime_buf[32];
    wchar_t           wctime_buf[32];
    char              strerror_buf[128];
    void             *tl_invalid_param_handler;
    int               per_thread_locale;
    HANDLE            thread_handle;
} UCRT_PTD;

/* Inline fast memory primitives (avoid compiler self-call traps) */
static __forceinline void ucrt_mcopy(void *dst, const void *src, size_t n)
{
    if (n) __movsb((unsigned char *)dst, (const unsigned char *)src, n);
}

static __forceinline void ucrt_mzero(void *dst, size_t n)
{
    if (n) __stosb((unsigned char *)dst, 0, n);
}

/* --------------------------------------------------- Cross-module APIs */

/* vcruntime140 imports */
extern void *__cdecl memcpy(void *dst, const void *src, size_t n);
extern void *__cdecl memmove(void *dst, const void *src, size_t n);
extern void *__cdecl memset(void *dst, int c, size_t n);
extern int   __cdecl memcmp(const void *a, const void *b, size_t n);
extern void *__cdecl memchr(const void *buf, int c, size_t n);
extern char *__cdecl strchr(const char *s, int c);
extern char *__cdecl strrchr(const char *s, int c);
extern char *__cdecl strstr(const char *hay, const char *needle);
extern wchar_t *__cdecl wcschr(const wchar_t *s, wchar_t c);
extern wchar_t *__cdecl wcsrchr(const wchar_t *s, wchar_t c);
extern wchar_t *__cdecl wcsstr(const wchar_t *hay, const wchar_t *needle);

/* ucrt_core.c */
UCRT_PTD *ucrt_get_ptd(void);
int      *__cdecl ucrt_errno_ptr(void);
unsigned long *__cdecl ucrt_doserrno_ptr(void);
void      ucrt_set_errno_from_win32(DWORD err);
void      __cdecl ucrt_invalid_param_noinfo(void);
void      __cdecl ucrt_invalid_param_noinfo_noreturn(void);
void     *__cdecl ucrt_malloc(size_t sz);
void     *__cdecl ucrt_calloc(size_t cnt, size_t sz);
void     *__cdecl ucrt_realloc(void *ptr, size_t sz);
void      __cdecl ucrt_free(void *ptr);
size_t    __cdecl ucrt_msize(void *ptr);
void      __cdecl ucrt_abort(void);
void      __cdecl ucrt_exit(int code);
void      __cdecl ucrt__exit(int code);

extern int       g_ucrt_fmode;
extern int       g_ucrt_commode;
extern int       g_ucrt_argc;
extern char    **g_ucrt_argv;
extern wchar_t **g_ucrt_wargv;
extern char    **g_ucrt_environ;
extern wchar_t **g_ucrt_wenviron;
extern char    **g_ucrt_initenv;
extern wchar_t **g_ucrt_winitenv;
extern char     *g_ucrt_acmdln;
extern wchar_t  *g_ucrt_wcmdln;
extern char     *g_ucrt_pgmptr;
extern wchar_t  *g_ucrt_wpgmptr;
extern int       g_ucrt_mb_cur_max;
extern const uint16_t *g_ucrt_pctype_ptr;
extern const char *g_ucrt_sys_errlist[];
extern int       g_ucrt_sys_nerr;

/* ucrt_str.c */
extern const uint16_t g_ucrt_pctype_table[384];
size_t   __cdecl ucrt_strlen(const char *s);
size_t   __cdecl ucrt_strnlen(const char *s, size_t maxlen);
size_t   __cdecl ucrt_wcslen(const wchar_t *s);
size_t   __cdecl ucrt_wcsnlen(const wchar_t *s, size_t maxlen);
int      __cdecl ucrt_strcmp(const char *a, const char *b);
int      __cdecl ucrt_strncmp(const char *a, const char *b, size_t n);
int      __cdecl ucrt_stricmp(const char *a, const char *b);
int      __cdecl ucrt_strnicmp(const char *a, const char *b, size_t n);
int      __cdecl ucrt_wcscmp(const wchar_t *a, const wchar_t *b);
int      __cdecl ucrt_wcsncmp(const wchar_t *a, const wchar_t *b, size_t n);
int      __cdecl ucrt_wcsicmp(const wchar_t *a, const wchar_t *b);
int      __cdecl ucrt_wcsnicmp(const wchar_t *a, const wchar_t *b, size_t n);
char    *__cdecl ucrt_strcpy(char *dst, const char *src);
wchar_t *__cdecl ucrt_wcscpy(wchar_t *dst, const wchar_t *src);
char    *__cdecl ucrt_strdup(const char *s);
wchar_t *__cdecl ucrt_wcsdup(const wchar_t *s);
int      __cdecl ucrt_tolower(int c);
int      __cdecl ucrt_toupper(int c);
ucrt_wint_t __cdecl ucrt_towlower(ucrt_wint_t c);
ucrt_wint_t __cdecl ucrt_towupper(ucrt_wint_t c);
int      __cdecl ucrt_isspace(int c);
int      __cdecl ucrt_iswspace(ucrt_wint_t c);
int      __cdecl ucrt_isdigit(int c);
int      __cdecl ucrt_iswdigit(ucrt_wint_t c);
int      __cdecl ucrt_isxdigit(int c);
int      __cdecl ucrt_iswxdigit(ucrt_wint_t c);
int      __cdecl ucrt_isalpha(int c);
int      __cdecl ucrt_iswalpha(ucrt_wint_t c);
double   __cdecl ucrt_strtod(const char *s, char **endptr);
float    __cdecl ucrt_strtof(const char *s, char **endptr);
double   __cdecl ucrt_wcstod(const wchar_t *s, wchar_t **endptr);
int64_t  __cdecl ucrt_strtoi64(const char *s, char **endptr, int radix);
uint64_t __cdecl ucrt_strtoui64(const char *s, char **endptr, int radix);
int64_t  __cdecl ucrt_wcstoi64(const wchar_t *s, wchar_t **endptr, int radix);
uint64_t __cdecl ucrt_wcstoui64(const wchar_t *s, wchar_t **endptr, int radix);
char    *__cdecl ucrt_strerror(int errnum);
size_t   __cdecl ucrt_mbstowcs(wchar_t *dst, const char *src, size_t maxc);
size_t   __cdecl ucrt_wcstombs(char *dst, const wchar_t *src, size_t maxc);
wchar_t *ucrt_a2w_alloc(const char *s);
char    *ucrt_w2a_alloc(const wchar_t *s);

/* ucrt_io.c */
void     ucrt_io_init(void);
int      __cdecl ucrt_open(const char *path, int oflag, ...);
int      __cdecl ucrt_wopen(const wchar_t *path, int oflag, ...);
errno_t  __cdecl ucrt_sopen_s(int *pfh, const char *path, int oflag, int shflag, int pmode);
errno_t  __cdecl ucrt_wsopen_s(int *pfh, const wchar_t *path, int oflag, int shflag, int pmode);
int      __cdecl ucrt_close(int fd);
int      __cdecl ucrt_read(int fd, void *buf, unsigned int count);
int      __cdecl ucrt_write(int fd, const void *buf, unsigned int count);
int64_t  __cdecl ucrt_lseeki64(int fd, int64_t offset, int origin);
long     __cdecl ucrt_lseek(int fd, long offset, int origin);
int      __cdecl ucrt_commit(int fd);
int      __cdecl ucrt_isatty(int fd);
int      __cdecl ucrt_setmode(int fd, int mode);
intptr_t __cdecl ucrt_get_osfhandle(int fd);
int      __cdecl ucrt_open_osfhandle(intptr_t osfhandle, int flags);
int      __cdecl ucrt_dup(int fd);
int      __cdecl ucrt_dup2(int fd1, int fd2);
int      __cdecl ucrt_pipe(int *pfds, unsigned int psize, int textmode);
int      __cdecl ucrt_eof(int fd);
int      __cdecl ucrt_remove(const char *path);
int      __cdecl ucrt_wremove(const wchar_t *path);
int      ucrt_fd_is_text(int fd);
ucrt_time64_t ucrt_filetime_to_time64(const FILETIME *ft);
void     ucrt_time64_to_filetime(ucrt_time64_t t, FILETIME *ft);

/* ucrt_stdio.c */
extern UCRT_FILE g_ucrt_iob[UCRT_MAX_FILES];
void     ucrt_stdio_init(void);
int      __cdecl ucrt_flushall(void);
int      __cdecl ucrt_fcloseall(void);
UCRT_FILE *__cdecl ucrt_iob_func(unsigned int idx);
int      __cdecl ucrt_fprintf(UCRT_FILE *f, const char *fmt, ...);
int      __cdecl ucrt_fflush(UCRT_FILE *f);

/* ucrt_math.c */
extern double g_ucrt_huge;
int      __cdecl ucrt_isnan(double x);
int      __cdecl ucrt_finite(double x);
double   __cdecl ucrt_fabs(double x);
double   __cdecl ucrt_floor(double x);
double   __cdecl ucrt_ceil(double x);
double   __cdecl ucrt_pow(double x, double y);
double   __cdecl ucrt_ldexp(double x, int exp);
double   __cdecl ucrt_frexp(double x, int *exp);
double   __cdecl ucrt_modf(double x, double *iptr);

/* ucrt_time.c */
extern long  g_ucrt_timezone;
extern int   g_ucrt_daylight;
extern char *g_ucrt_tzname[2];
ucrt_time64_t __cdecl ucrt_time64(ucrt_time64_t *t);
errno_t __cdecl ucrt_gmtime64_s(UCRT_TM *out, const ucrt_time64_t *t);
errno_t __cdecl ucrt_localtime64_s(UCRT_TM *out, const ucrt_time64_t *t);
void    ucrt_time_init(void);

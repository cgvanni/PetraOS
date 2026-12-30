/* ucrt_io.c -- POSIX-over-Win32 FD table, filesystem, stat,
 * findfirst/findnext, path helpers, utime, and console I/O for PetraOS ucrtbase.dll.
 */
#include "ucrt_int.h"

extern int __cdecl ucrt_stdio_common_vswprintf(uint64_t options, wchar_t *buf, size_t count,
                                               const wchar_t *fmt, void *loc, va_list ap);

/* --------------------------------------------------- Internal constants & state */

#define UCRT_TICKS_PER_SEC 10000000ULL

#define FD_OPEN   0x01u
#define FD_TEXT   0x02u
#define FD_APPEND 0x04u
#define FD_PIPE   0x08u
#define FD_DEV    0x10u
#define FD_EOF    0x20u
#define FD_STD    0x40u

/* Locking modes (<sys/locking.h>) */
#define U_LK_UNLCK  0
#define U_LK_LOCK   1
#define U_LK_NBLCK  2
#define U_LK_RLCK   3
#define U_LK_NBRLCK 4

#define U_SH_SECURE 0x80

typedef struct _UCRT_FD_ENTRY {
    SRWLOCK lock;
    HANDLE handle;
    uint32_t flags;
    int textmode;
    int open_flags;
    int peek_byte;
    int last_read_cr_stripped;
} UCRT_FD_ENTRY;

static UCRT_FD_ENTRY g_fds[UCRT_MAX_FDS];
static SRWLOCK g_fd_lock = SRWLOCK_INIT;
static volatile LONG g_io_init_state = 0;
static volatile LONG g_umask = 0;

/* Console pushback state */
static SRWLOCK g_con_lock = SRWLOCK_INIT;
static int g_con_unget = -1;
static int g_con_ungetw = -1;

/* --------------------------------------------------- Time conversion helpers */

ucrt_time64_t ucrt_filetime_to_time64(const FILETIME *ft)
{
    if (!ft) {
        return 0;
    }

    uint64_t v = ((uint64_t)ft->dwHighDateTime << 32) | (uint64_t)ft->dwLowDateTime;
    if (v < UCRT_EPOCH_DIFF_100NS) {
        return 0;
    }

    return (ucrt_time64_t)((v - UCRT_EPOCH_DIFF_100NS) / UCRT_TICKS_PER_SEC);
}

void ucrt_time64_to_filetime(ucrt_time64_t t, FILETIME *ft)
{
    if (!ft) {
        return;
    }

    if (t < 0) {
        ft->dwLowDateTime = 0;
        ft->dwHighDateTime = 0;
        return;
    }

    uint64_t v = (uint64_t)t * UCRT_TICKS_PER_SEC + UCRT_EPOCH_DIFF_100NS;
    ft->dwLowDateTime = (DWORD)(v & 0xFFFFFFFFULL);
    ft->dwHighDateTime = (DWORD)(v >> 32);
}

/* --------------------------------------------------- FD table initialization & helpers */

static uint32_t fd_type_flags(HANDLE h)
{
    if (!h || h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    DWORD ft = GetFileType(h);
    if (ft == FILE_TYPE_CHAR) {
        return FD_DEV;
    }

    if (ft == FILE_TYPE_PIPE) {
        return FD_PIPE;
    }

    return 0;
}

static int textmode_uses_byte_crlf(int tm) { return (tm == U_O_TEXT || tm == U_O_U8TEXT); }

static void fd_bind_std(int fd, DWORD std_id, int open_flags)
{
    HANDLE h = GetStdHandle(std_id);
    if (!h) {
        h = INVALID_HANDLE_VALUE;
    }

    int is_bin = (g_ucrt_fmode == U_O_BINARY);
    g_fds[fd].handle = h;
    g_fds[fd].textmode = is_bin ? U_O_BINARY : U_O_TEXT;
    g_fds[fd].open_flags = open_flags | g_fds[fd].textmode;
    g_fds[fd].flags = FD_OPEN | FD_STD | (is_bin ? 0u : FD_TEXT) | fd_type_flags(h);
    g_fds[fd].peek_byte = -1;
    g_fds[fd].last_read_cr_stripped = 0;
}

void ucrt_io_init(void)
{
    if (InterlockedCompareExchange(&g_io_init_state, 1, 0) == 0) {
        AcquireSRWLockExclusive(&g_fd_lock);
        for (int i = 0; i < UCRT_MAX_FDS; i++) {
            InitializeSRWLock(&g_fds[i].lock);
            g_fds[i].handle = INVALID_HANDLE_VALUE;
            g_fds[i].flags = 0;
            g_fds[i].textmode = U_O_BINARY;
            g_fds[i].open_flags = 0;
            g_fds[i].peek_byte = -1;
            g_fds[i].last_read_cr_stripped = 0;
        }
        fd_bind_std(STDIN_FILENO, STD_INPUT_HANDLE, U_O_RDONLY);
        fd_bind_std(STDOUT_FILENO, STD_OUTPUT_HANDLE, U_O_WRONLY);
        fd_bind_std(STDERR_FILENO, STD_ERROR_HANDLE, U_O_WRONLY);
        ReleaseSRWLockExclusive(&g_fd_lock);
        InterlockedExchange(&g_io_init_state, 2);
    } else {
        while (InterlockedCompareExchange(&g_io_init_state, 2, 2) != 2) {
            Sleep(0);
        }
    }
}

static void ensure_io_init(void)
{
    if (InterlockedCompareExchange(&g_io_init_state, 2, 2) != 2) {
        ucrt_io_init();
    }
}

static int fd_alloc_locked(void)
{
    for (int i = 0; i < UCRT_MAX_FDS; i++) {
        if (!(g_fds[i].flags & FD_OPEN)) {
            return i;
        }
    }
    return -1;
}

static int fd_snapshot(int fd, HANDLE *out_h, uint32_t *out_flags)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        return 0;
    }

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        return 0;
    }

    if (out_h) {
        *out_h = h;
    }

    if (out_flags) {
        *out_flags = fl;
    }

    return 1;
}

int ucrt_fd_is_text(int fd)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        return 0;
    }

    AcquireSRWLockShared(&g_fd_lock);
    int res = ((g_fds[fd].flags & (FD_OPEN | FD_TEXT)) == (FD_OPEN | FD_TEXT)) ? 1 : 0;
    ReleaseSRWLockShared(&g_fd_lock);
    return res;
}

void ucrt_io_set_append(int fd)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        return;
    }

    AcquireSRWLockExclusive(&g_fd_lock);

    if (g_fds[fd].flags & FD_OPEN) {
        g_fds[fd].flags |= FD_APPEND;
        g_fds[fd].open_flags |= U_O_APPEND;
    }

    ReleaseSRWLockExclusive(&g_fd_lock);
}

int ucrt_io_get_textmode(int fd)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        return U_O_BINARY;
    }

    AcquireSRWLockShared(&g_fd_lock);
    int tm = (g_fds[fd].flags & FD_OPEN) ? g_fds[fd].textmode : U_O_BINARY;
    ReleaseSRWLockShared(&g_fd_lock);
    return tm;
}

int ucrt_io_last_read_stripped_cr(int fd)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        return 0;
    }

    AcquireSRWLockShared(&g_fd_lock);
    int res = ((g_fds[fd].flags & FD_OPEN) && g_fds[fd].last_read_cr_stripped) ? 1 : 0;
    ReleaseSRWLockShared(&g_fd_lock);
    return res;
}

/* --------------------------------------------------- Low-level open / close */

errno_t __cdecl ucrt_wsopen_s(int *pfh, const wchar_t *path, int oflag, int shflag, int pmode)
{
    ensure_io_init();

    if (!pfh) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    *pfh = -1;

    if (!path || !path[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    DWORD access = 0;
    switch (oflag & _O_ACCMODE) {
    case U_O_RDONLY: access = GENERIC_READ; break;
    case U_O_WRONLY: access = GENERIC_WRITE; break;
    case U_O_RDWR: access = GENERIC_READ | GENERIC_WRITE; break;
    default: *ucrt_errno_ptr() = U_EINVAL; return U_EINVAL;
    }

    DWORD share = 0;
    switch (shflag) {
    case U_SH_DENYRW: share = 0; break;
    case U_SH_DENYWR: share = FILE_SHARE_READ; break;
    case U_SH_DENYRD: share = FILE_SHARE_WRITE; break;
    case U_SH_COMPAT:
    case U_SH_DENYNO: share = FILE_SHARE_READ | FILE_SHARE_WRITE; break;
    case U_SH_SECURE: share = ((oflag & _O_ACCMODE) == U_O_RDONLY) ? FILE_SHARE_READ : 0; break;
    default: *ucrt_errno_ptr() = U_EINVAL; return U_EINVAL;
    }

    DWORD disp = OPEN_EXISTING;

    int cf = oflag & (U_O_CREAT | U_O_EXCL | U_O_TRUNC);
    if ((cf & (U_O_CREAT | U_O_EXCL)) == (U_O_CREAT | U_O_EXCL)) {
        disp = CREATE_NEW;
    } else if ((cf & (U_O_CREAT | U_O_TRUNC)) == (U_O_CREAT | U_O_TRUNC)) {
        disp = CREATE_ALWAYS;
    } else if (cf & U_O_CREAT) {
        disp = OPEN_ALWAYS;
    } else if (cf & U_O_TRUNC) {
        disp = TRUNCATE_EXISTING;
    } else {
        disp = OPEN_EXISTING;
    }

    DWORD attrs = FILE_ATTRIBUTE_NORMAL;

    if (oflag & U_O_CREAT) {
        int eff_mode = pmode & ~(int)g_umask;
        if (!(eff_mode & U_S_IWRITE)) {
            attrs = FILE_ATTRIBUTE_READONLY;
        }
    }

    if (oflag & U_O_TEMPORARY) {
        attrs |= FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE;
        share |= FILE_SHARE_DELETE;
    }

    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = (oflag & U_O_NOINHERIT) ? FALSE : TRUE;

    HANDLE h = CreateFileW(path, access, share, &sa, disp, attrs, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        ucrt_set_errno_from_win32(GetLastError());
        return *ucrt_errno_ptr();
    }

    int textmode;

    if (oflag & U_O_BINARY) {
        textmode = U_O_BINARY;
    } else if (oflag & U_O_U8TEXT) {
        textmode = U_O_U8TEXT;
    } else if (oflag & U_O_U16TEXT) {
        textmode = U_O_U16TEXT;
    } else if (oflag & U_O_WTEXT) {
        textmode = U_O_WTEXT;
    } else if (oflag & U_O_TEXT) {
        textmode = U_O_TEXT;
    } else {
        textmode = (g_ucrt_fmode == U_O_BINARY) ? U_O_BINARY : U_O_TEXT;
    }

    uint32_t fl = FD_OPEN | fd_type_flags(h);

    if (textmode_uses_byte_crlf(textmode)) {
        fl |= FD_TEXT;
    }

    if (oflag & U_O_APPEND) {
        fl |= FD_APPEND;

        if (!(fl & (FD_DEV | FD_PIPE))) {
            LARGE_INTEGER zero;
            zero.QuadPart = 0;
            SetFilePointerEx(h, zero, NULL, FILE_END);
        }
    }

    AcquireSRWLockExclusive(&g_fd_lock);

    int fd = fd_alloc_locked();
    if (fd >= 0) {
        g_fds[fd].handle = h;
        g_fds[fd].flags = fl;
        g_fds[fd].textmode = textmode;
        g_fds[fd].open_flags = oflag;
        g_fds[fd].peek_byte = -1;
        g_fds[fd].last_read_cr_stripped = 0;
    }

    ReleaseSRWLockExclusive(&g_fd_lock);

    if (fd < 0) {
        CloseHandle(h);
        *ucrt_errno_ptr() = U_EMFILE;
        return U_EMFILE;
    }

    *pfh = fd;
    return 0;
}

errno_t __cdecl ucrt_sopen_s(int *pfh, const char *path, int oflag, int shflag, int pmode)
{
    if (!pfh) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    *pfh = -1;

    if (!path) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    wchar_t *wpath = ucrt_a2w_alloc(path);
    if (!wpath) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return U_ENOMEM;
    }

    errno_t err = ucrt_wsopen_s(pfh, wpath, oflag, shflag, pmode);
    ucrt_free(wpath);
    return err;
}

int __cdecl ucrt_wopen(const wchar_t *path, int oflag, ...)
{
    int pmode = 0;

    if (oflag & U_O_CREAT) {
        va_list ap;
        va_start(ap, oflag);
        pmode = va_arg(ap, int);
        va_end(ap);
    }

    int fd = -1;
    if (ucrt_wsopen_s(&fd, path, oflag, U_SH_DENYNO, pmode) != 0) {
        return -1;
    }

    return fd;
}

int __cdecl ucrt_open(const char *path, int oflag, ...)
{
    int pmode = 0;

    if (oflag & U_O_CREAT) {
        va_list ap;
        va_start(ap, oflag);
        pmode = va_arg(ap, int);
        va_end(ap);
    }

    int fd = -1;
    if (ucrt_sopen_s(&fd, path, oflag, U_SH_DENYNO, pmode) != 0) {
        return -1;
    }

    return fd;
}

int __cdecl ucrt_open_osfhandle(intptr_t osfhandle, int flags)
{
    ensure_io_init();

    HANDLE h = (HANDLE)osfhandle;
    if (h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    SetLastError(0);

    DWORD ft = GetFileType(h);
    if (ft == FILE_TYPE_UNKNOWN && GetLastError() != 0) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    int textmode = U_O_BINARY;

    if (flags & U_O_U8TEXT) {
        textmode = U_O_U8TEXT;
    } else if (flags & U_O_U16TEXT) {
        textmode = U_O_U16TEXT;
    } else if (flags & U_O_WTEXT) {
        textmode = U_O_WTEXT;
    } else if (flags & U_O_TEXT) {
        textmode = U_O_TEXT;
    }

    uint32_t fl = FD_OPEN;

    if (ft == FILE_TYPE_CHAR) {
        fl |= FD_DEV;
    } else if (ft == FILE_TYPE_PIPE) {
        fl |= FD_PIPE;
    }

    if (textmode_uses_byte_crlf(textmode)) {
        fl |= FD_TEXT;
    }

    if (flags & U_O_APPEND) {
        fl |= FD_APPEND;
    }

    AcquireSRWLockExclusive(&g_fd_lock);

    int fd = fd_alloc_locked();
    if (fd >= 0) {
        g_fds[fd].handle = h;
        g_fds[fd].flags = fl;
        g_fds[fd].textmode = textmode;
        g_fds[fd].open_flags = flags;
        g_fds[fd].peek_byte = -1;
        g_fds[fd].last_read_cr_stripped = 0;
    }

    ReleaseSRWLockExclusive(&g_fd_lock);

    if (fd < 0) {
        *ucrt_errno_ptr() = U_EMFILE;
        return -1;
    }

    return fd;
}

intptr_t __cdecl ucrt_get_osfhandle(int fd)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!fd_snapshot(fd, &h, NULL)) {
        *ucrt_errno_ptr() = U_EBADF;
        return (intptr_t)-1;
    }

    return (intptr_t)h;
}

int __cdecl ucrt_close(int fd)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    AcquireSRWLockExclusive(&g_fds[fd].lock);
    AcquireSRWLockExclusive(&g_fd_lock);

    if (!(g_fds[fd].flags & FD_OPEN)) {
        ReleaseSRWLockExclusive(&g_fd_lock);
        ReleaseSRWLockExclusive(&g_fds[fd].lock);
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    HANDLE h = g_fds[fd].handle;
    int shared_std = 0;

    if (fd < 3 && h != INVALID_HANDLE_VALUE && h != NULL) {
        for (int i = 0; i < 3; i++) {
            if (i != fd && (g_fds[i].flags & FD_OPEN) && g_fds[i].handle == h) {
                shared_std = 1;
                break;
            }
        }
    }

    g_fds[fd].handle = INVALID_HANDLE_VALUE;
    g_fds[fd].flags = 0;
    g_fds[fd].textmode = U_O_BINARY;
    g_fds[fd].open_flags = 0;
    g_fds[fd].peek_byte = -1;
    g_fds[fd].last_read_cr_stripped = 0;
    ReleaseSRWLockExclusive(&g_fd_lock);

    int rc = 0;

    if (!shared_std && h != INVALID_HANDLE_VALUE && h != NULL) {
        if (!CloseHandle(h)) {
            ucrt_set_errno_from_win32(GetLastError());
            rc = -1;
        }
    }

    ReleaseSRWLockExclusive(&g_fds[fd].lock);
    return rc;
}

/* --------------------------------------------------- Read / Write */

int __cdecl ucrt_read(int fd, void *buf, unsigned int count)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    if (count > 0 && !buf) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (count > INT_MAX) {
        count = INT_MAX;
    }

    int rc = 0;
    AcquireSRWLockExclusive(&g_fds[fd].lock);

    AcquireSRWLockExclusive(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    int tm = g_fds[fd].textmode;
    int saved_peek = g_fds[fd].peek_byte;

    if (count > 0 && (fl & FD_OPEN) && h != INVALID_HANDLE_VALUE && h != NULL) {
        g_fds[fd].peek_byte = -1;
        g_fds[fd].last_read_cr_stripped = 0;
    }

    ReleaseSRWLockExclusive(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        rc = -1;
        goto out;
    }

    if (count == 0) {
        rc = 0;
        goto out;
    }

    unsigned char *out = (unsigned char *)buf;

    /* Binary / UTF-16LE mode */
    if (!(fl & FD_TEXT)) {
        if ((fl & FD_DEV) && (tm == U_O_U16TEXT || tm == U_O_WTEXT) && saved_peek < 0 &&
            count >= 2u) {
            DWORD max_chars = count / 2u;

            DWORD got_chars = 0;
            if (ReadConsoleW(h, out, max_chars, &got_chars, NULL)) {
                rc = (int)(got_chars * 2u);
                goto out;
            }
        }

        unsigned int off = 0;

        if (saved_peek >= 0) {
            out[off++] = (unsigned char)saved_peek;

            if (off == count || (fl & (FD_PIPE | FD_DEV))) {
                rc = (int)off;
                goto out;
            }
        }

        DWORD got = 0;
        if (!ReadFile(h, out + off, count - off, &got, NULL)) {
            DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) {
                rc = (int)off;
                goto out;
            }

            if (off > 0) {
                rc = (int)off;
                goto out;
            }

            ucrt_set_errno_from_win32(err);
            rc = -1;
            goto out;
        }

        rc = (int)(off + got);
        goto out;
    }

    /* Text mode: translate \r\n -> \n and stop on Ctrl-Z (0x1A) */
    if (fl & FD_EOF) {
        rc = 0;
        goto out;
    }

    unsigned int raw_len = 0;

    if (saved_peek >= 0) {
        out[raw_len++] = (unsigned char)saved_peek;
    }

    if (raw_len < count && !(saved_peek >= 0 && (fl & (FD_PIPE | FD_DEV)))) {
        DWORD got = 0;
        if (!ReadFile(h, out + raw_len, count - raw_len, &got, NULL)) {
            DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) {
                got = 0;
            } else if (raw_len == 0) {
                ucrt_set_errno_from_win32(err);
                rc = -1;
                goto out;
            } else {
                got = 0;
            }
        }

        raw_len += got;
    }

    if (raw_len == 0) {
        rc = 0;
        goto out;
    }

    unsigned int dst = 0;
    int hit_eof = 0;
    int new_peek = -1;
    int cr_stripped = 0;

    for (unsigned int i = 0; i < raw_len; i++) {
        unsigned char c = out[i];
        if (c == 0x1Au && !(fl & FD_DEV)) {
            hit_eof = 1;
            break;
        }

        if (c == '\r') {
            if (i + 1 < raw_len) {
                if (out[i + 1] == '\n') {
                    out[dst++] = '\n';
                    i++;
                    cr_stripped = 1;
                } else {
                    out[dst++] = '\r';
                }
            } else {
                /* Trailing '\r' at end of read buffer */
                if (fl & FD_DEV) {
                    /* Do not block-peek a second byte on character devices */
                    out[dst++] = '\r';
                } else {
                    int can_peek = 1;

                    if (fl & FD_PIPE) {
                        DWORD avail = 0;
                        if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL) || avail == 0) {
                            can_peek = 0;
                        }
                    }

                    if (can_peek) {
                        unsigned char next_c = 0;

                        DWORD got1 = 0;
                        if (ReadFile(h, &next_c, 1, &got1, NULL) && got1 == 1) {
                            if (next_c == '\n') {
                                out[dst++] = '\n';
                                cr_stripped = 1;
                            } else {
                                out[dst++] = '\r';
                                /* Push back on seekable file, else store in peek_byte */
                                LARGE_INTEGER back;
                                back.QuadPart = -1;

                                if ((fl & (FD_DEV | FD_PIPE)) ||
                                    !SetFilePointerEx(h, back, NULL, FILE_CURRENT)) {
                                    new_peek = (int)next_c;
                                }
                            }
                        } else {
                            out[dst++] = '\r';
                        }
                    } else {
                        out[dst++] = '\r';
                    }
                }
            }
        } else {
            out[dst++] = c;
        }
    }

    if (hit_eof || new_peek >= 0 || cr_stripped) {
        AcquireSRWLockExclusive(&g_fd_lock);

        if ((g_fds[fd].flags & FD_OPEN) && g_fds[fd].handle == h) {
            if (hit_eof) {
                g_fds[fd].flags |= FD_EOF;
            }

            if (new_peek >= 0) {
                g_fds[fd].peek_byte = new_peek;
            }

            if (cr_stripped) {
                g_fds[fd].last_read_cr_stripped = 1;
            }
        }

        ReleaseSRWLockExclusive(&g_fd_lock);
    }

    rc = (int)dst;

out:
    ReleaseSRWLockExclusive(&g_fds[fd].lock);
    return rc;
}

int __cdecl ucrt_write(int fd, const void *buf, unsigned int count)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    if (count > 0 && !buf) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (count > INT_MAX) {
        count = INT_MAX;
    }

    int rc = 0;
    AcquireSRWLockExclusive(&g_fds[fd].lock);

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    int tm = g_fds[fd].textmode;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        rc = -1;
        goto out;
    }

    if (count == 0) {
        rc = 0;
        goto out;
    }

    if (fl & FD_APPEND) {
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        SetFilePointerEx(h, zero, NULL, FILE_END);
    }

    if (!(fl & FD_TEXT)) {
        if ((fl & FD_DEV) && (tm == U_O_U16TEXT || tm == U_O_WTEXT) && count >= 2u) {
            DWORD nchars = count / 2u;

            DWORD written_chars = 0;
            if (WriteConsoleW(h, buf, nchars, &written_chars, NULL)) {
                rc = (int)(written_chars * 2u);
                goto out;
            }
        }

        DWORD written = 0;
        if (!WriteFile(h, buf, count, &written, NULL)) {
            ucrt_set_errno_from_win32(GetLastError());
            rc = -1;
            goto out;
        }

        rc = (int)written;
        goto out;
    }

    /* Text mode: expand \n -> \r\n and return source bytes consumed */
    const unsigned char *src = (const unsigned char *)buf;
    unsigned int total_src = 0;
    unsigned char tmp[2048];

    while (total_src < count) {
        unsigned int out_len = 0;
        unsigned int chunk_src = 0;
        while (total_src + chunk_src < count && out_len + 2 <= sizeof(tmp)) {
            unsigned char ch = src[total_src + chunk_src];
            if (ch == '\n') {
                tmp[out_len++] = '\r';
                tmp[out_len++] = '\n';
            } else {
                tmp[out_len++] = ch;
            }

            chunk_src++;
        }

        DWORD written = 0;
        if (!WriteFile(h, tmp, out_len, &written, NULL)) {
            if (total_src > 0) {
                rc = (int)total_src;
                goto out;
            }

            ucrt_set_errno_from_win32(GetLastError());
            rc = -1;
            goto out;
        }

        if (written == out_len) {
            total_src += chunk_src;
        } else {
            unsigned int w = 0, s = 0;
            while (s < chunk_src && w < written) {
                if (src[total_src + s] == '\n') {
                    if (w + 2 <= written) {
                        w += 2;
                        s++;
                    } else {
                        break;
                    }
                } else {
                    w++;
                    s++;
                }
            }
            total_src += s;
            break;
        }
    }

    rc = (int)total_src;

out:
    ReleaseSRWLockExclusive(&g_fds[fd].lock);
    return rc;
}

/* --------------------------------------------------- Seek / Tell / Size / Commit / Dup / Pipe /
 * Misc */

int64_t __cdecl ucrt_lseeki64(int fd, int64_t offset, int origin)
{
    ensure_io_init();
    DWORD method;
    switch (origin) {
    case U_SEEK_SET: method = FILE_BEGIN; break;
    case U_SEEK_CUR: method = FILE_CURRENT; break;
    case U_SEEK_END: method = FILE_END; break;
    default: *ucrt_errno_ptr() = U_EINVAL; return -1;
    }

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    int64_t rc = -1;
    AcquireSRWLockExclusive(&g_fds[fd].lock);

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    int peek = g_fds[fd].peek_byte;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        goto out;
    }

    if (fl & (FD_PIPE | FD_DEV)) {
        *ucrt_errno_ptr() = U_ESPIPE;
        goto out;
    }

    if (origin == U_SEEK_CUR && offset == 0) {
        LARGE_INTEGER zero, curpos;
        zero.QuadPart = 0;
        curpos.QuadPart = 0;

        if (!SetFilePointerEx(h, zero, &curpos, FILE_CURRENT)) {
            ucrt_set_errno_from_win32(GetLastError());
            goto out;
        }

        int64_t pos = curpos.QuadPart - (peek >= 0 ? 1 : 0);
        rc = (pos < 0) ? 0 : pos;
        goto out;
    }

    int64_t adj_offset = offset;

    if (origin == U_SEEK_CUR && peek >= 0) {
        adj_offset -= 1;
    }

    LARGE_INTEGER dist, newpos;
    dist.QuadPart = adj_offset;
    newpos.QuadPart = 0;

    if (!SetFilePointerEx(h, dist, &newpos, method)) {
        ucrt_set_errno_from_win32(GetLastError());
        goto out;
    }

    AcquireSRWLockExclusive(&g_fd_lock);

    if ((g_fds[fd].flags & FD_OPEN) && g_fds[fd].handle == h) {
        g_fds[fd].peek_byte = -1;
        g_fds[fd].flags &= ~FD_EOF;
    }

    ReleaseSRWLockExclusive(&g_fd_lock);

    rc = newpos.QuadPart;

out:
    ReleaseSRWLockExclusive(&g_fds[fd].lock);
    return rc;
}

long __cdecl ucrt_lseek(int fd, long offset, int origin)
{
    int64_t r = ucrt_lseeki64(fd, (int64_t)offset, origin);
    if (r < 0) {
        return -1L;
    }

    if (r > LONG_MAX) {
        *ucrt_errno_ptr() = U_ERANGE;
        return -1L;
    }

    return (long)r;
}

int64_t __cdecl ucrt_telli64(int fd) { return ucrt_lseeki64(fd, 0, U_SEEK_CUR); }

long __cdecl ucrt_tell(int fd) { return ucrt_lseek(fd, 0, U_SEEK_CUR); }

int64_t __cdecl ucrt_filelengthi64(int fd)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!fd_snapshot(fd, &h, NULL)) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    LARGE_INTEGER sz;
    sz.QuadPart = 0;

    if (!GetFileSizeEx(h, &sz)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return sz.QuadPart;
}

long __cdecl ucrt_filelength(int fd)
{
    int64_t r = ucrt_filelengthi64(fd);
    if (r < 0) {
        return -1L;
    }

    if (r > LONG_MAX) {
        *ucrt_errno_ptr() = U_ERANGE;
        return -1L;
    }

    return (long)r;
}

errno_t __cdecl ucrt_chsize_s(int fd, int64_t size)
{
    ensure_io_init();

    if (size < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return U_EBADF;
    }

    errno_t rc = 0;
    AcquireSRWLockExclusive(&g_fds[fd].lock);

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        rc = U_EBADF;
        goto out;
    }

    LARGE_INTEGER zero, orig, target;
    zero.QuadPart = 0;
    orig.QuadPart = 0;
    target.QuadPart = size;

    if (!SetFilePointerEx(h, zero, &orig, FILE_CURRENT)) {
        ucrt_set_errno_from_win32(GetLastError());
        rc = *ucrt_errno_ptr();
        goto out;
    }

    if (!SetFilePointerEx(h, target, NULL, FILE_BEGIN)) {
        ucrt_set_errno_from_win32(GetLastError());
        rc = *ucrt_errno_ptr();
        goto out;
    }

    BOOL ok = SetEndOfFile(h);
    DWORD err = ok ? 0 : GetLastError();
    SetFilePointerEx(h, orig, NULL, FILE_BEGIN);

    if (!ok) {
        ucrt_set_errno_from_win32(err);
        rc = *ucrt_errno_ptr();
        goto out;
    }

out:
    ReleaseSRWLockExclusive(&g_fds[fd].lock);
    return rc;
}

int __cdecl ucrt_chsize(int fd, long size)
{
    return (ucrt_chsize_s(fd, (int64_t)size) == 0) ? 0 : -1;
}

int __cdecl ucrt_commit(int fd)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    int rc = 0;
    AcquireSRWLockExclusive(&g_fds[fd].lock);

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        rc = -1;
        goto out;
    }

    if (!FlushFileBuffers(h)) {
        ucrt_set_errno_from_win32(GetLastError());
        rc = -1;
        goto out;
    }

out:
    ReleaseSRWLockExclusive(&g_fds[fd].lock);
    return rc;
}

int __cdecl ucrt_dup(int fd)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    int tm = g_fds[fd].textmode;
    int of = g_fds[fd].open_flags;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    HANDLE dup_h = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup_h, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    AcquireSRWLockExclusive(&g_fd_lock);

    int new_fd = fd_alloc_locked();
    if (new_fd >= 0) {
        g_fds[new_fd].handle = dup_h;
        g_fds[new_fd].flags = (fl & ~(FD_STD | FD_EOF));
        g_fds[new_fd].textmode = tm;
        g_fds[new_fd].open_flags = of;
        g_fds[new_fd].peek_byte = -1;
        g_fds[new_fd].last_read_cr_stripped = 0;
    }

    ReleaseSRWLockExclusive(&g_fd_lock);

    if (new_fd < 0) {
        CloseHandle(dup_h);
        *ucrt_errno_ptr() = U_EMFILE;
        return -1;
    }

    return new_fd;
}

int __cdecl ucrt_dup2(int fd1, int fd2)
{
    ensure_io_init();

    if (fd1 < 0 || fd1 >= UCRT_MAX_FDS || fd2 < 0 || fd2 >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd1].flags;
    HANDLE h = g_fds[fd1].handle;
    int tm = g_fds[fd1].textmode;
    int of = g_fds[fd1].open_flags;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    if (fd1 == fd2) {
        return 0;
    }

    HANDLE dup_h = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup_h, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    AcquireSRWLockExclusive(&g_fds[fd2].lock);
    AcquireSRWLockExclusive(&g_fd_lock);
    HANDLE old_h = INVALID_HANDLE_VALUE;
    int old_shared_std = 0;

    if (g_fds[fd2].flags & FD_OPEN) {
        old_h = g_fds[fd2].handle;
        if (fd2 < 3 && old_h != INVALID_HANDLE_VALUE && old_h != NULL) {
            for (int i = 0; i < 3; i++) {
                if (i != fd2 && (g_fds[i].flags & FD_OPEN) && g_fds[i].handle == old_h) {
                    old_shared_std = 1;
                    break;
                }
            }
        }
    }

    g_fds[fd2].handle = dup_h;
    g_fds[fd2].flags = (fl & ~FD_EOF) | (fd2 < 3 ? FD_STD : 0u);
    g_fds[fd2].textmode = tm;
    g_fds[fd2].open_flags = of;
    g_fds[fd2].peek_byte = -1;
    g_fds[fd2].last_read_cr_stripped = 0;
    ReleaseSRWLockExclusive(&g_fd_lock);

    if (fd2 == STDIN_FILENO) {
        SetStdHandle(STD_INPUT_HANDLE, dup_h);
    } else if (fd2 == STDOUT_FILENO) {
        SetStdHandle(STD_OUTPUT_HANDLE, dup_h);
    } else if (fd2 == STDERR_FILENO) {
        SetStdHandle(STD_ERROR_HANDLE, dup_h);
    }

    if (!old_shared_std && old_h != INVALID_HANDLE_VALUE && old_h != NULL) {
        CloseHandle(old_h);
    }

    ReleaseSRWLockExclusive(&g_fds[fd2].lock);
    return 0;
}

int __cdecl ucrt_pipe(int *pfds, unsigned int psize, int textmode)
{
    ensure_io_init();

    if (!pfds) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = (textmode & U_O_NOINHERIT) ? FALSE : TRUE;

    HANDLE hRead = INVALID_HANDLE_VALUE, hWrite = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&hRead, &hWrite, &sa, psize)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    int tm;

    if (textmode & U_O_BINARY) {
        tm = U_O_BINARY;
    } else if (textmode & U_O_U8TEXT) {
        tm = U_O_U8TEXT;
    } else if (textmode & U_O_U16TEXT) {
        tm = U_O_U16TEXT;
    } else if (textmode & U_O_WTEXT) {
        tm = U_O_WTEXT;
    } else if (textmode & U_O_TEXT) {
        tm = U_O_TEXT;
    } else {
        tm = (g_ucrt_fmode == U_O_BINARY) ? U_O_BINARY : U_O_TEXT;
    }

    uint32_t fl = FD_OPEN | FD_PIPE | (textmode_uses_byte_crlf(tm) ? FD_TEXT : 0u);

    AcquireSRWLockExclusive(&g_fd_lock);
    int rfd = fd_alloc_locked();
    int wfd = -1;

    if (rfd >= 0) {
        g_fds[rfd].handle = hRead;
        g_fds[rfd].flags = fl;
        g_fds[rfd].textmode = tm;
        g_fds[rfd].open_flags = U_O_RDONLY | tm;
        g_fds[rfd].peek_byte = -1;
        g_fds[rfd].last_read_cr_stripped = 0;

        wfd = fd_alloc_locked();
        if (wfd >= 0) {
            g_fds[wfd].handle = hWrite;
            g_fds[wfd].flags = fl;
            g_fds[wfd].textmode = tm;
            g_fds[wfd].open_flags = U_O_WRONLY | tm;
            g_fds[wfd].peek_byte = -1;
            g_fds[wfd].last_read_cr_stripped = 0;
        } else {
            g_fds[rfd].handle = INVALID_HANDLE_VALUE;
            g_fds[rfd].flags = 0;
            rfd = -1;
        }
    }

    ReleaseSRWLockExclusive(&g_fd_lock);

    if (rfd < 0 || wfd < 0) {
        CloseHandle(hRead);
        CloseHandle(hWrite);
        *ucrt_errno_ptr() = U_EMFILE;
        return -1;
    }

    pfds[0] = rfd;
    pfds[1] = wfd;
    return 0;
}

int __cdecl ucrt_eof(int fd)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    int peek = g_fds[fd].peek_byte;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    if (fl & FD_EOF) {
        return 1;
    }

    if (peek >= 0) {
        return 0;
    }

    LARGE_INTEGER zero, cur, sz;
    zero.QuadPart = 0;
    cur.QuadPart = 0;
    sz.QuadPart = 0;

    if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT) || !GetFileSizeEx(h, &sz)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return (cur.QuadPart >= sz.QuadPart) ? 1 : 0;
}

int __cdecl ucrt_isatty(int fd)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!fd_snapshot(fd, &h, NULL)) {
        return 0;
    }

    return (GetFileType(h) == FILE_TYPE_CHAR) ? 1 : 0;
}

int __cdecl ucrt_setmode(int fd, int mode)
{
    ensure_io_init();

    if (mode != U_O_TEXT && mode != U_O_BINARY && mode != U_O_WTEXT && mode != U_O_U16TEXT &&
        mode != U_O_U8TEXT) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    AcquireSRWLockExclusive(&g_fd_lock);

    if (!(g_fds[fd].flags & FD_OPEN)) {
        ReleaseSRWLockExclusive(&g_fd_lock);
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    int old_mode = g_fds[fd].textmode;
    g_fds[fd].textmode = mode;

    if (textmode_uses_byte_crlf(mode)) {
        g_fds[fd].flags |= FD_TEXT;
    } else {
        g_fds[fd].flags &= ~FD_TEXT;
    }

    ReleaseSRWLockExclusive(&g_fd_lock);
    return old_mode;
}

int __cdecl ucrt_locking(int fd, int mode, long nbytes)
{
    ensure_io_init();

    if (fd < 0 || fd >= UCRT_MAX_FDS) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    if (nbytes < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    int rc = -1;
    AcquireSRWLockExclusive(&g_fds[fd].lock);

    AcquireSRWLockShared(&g_fd_lock);
    uint32_t fl = g_fds[fd].flags;
    HANDLE h = g_fds[fd].handle;
    ReleaseSRWLockShared(&g_fd_lock);

    if (!(fl & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NULL) {
        *ucrt_errno_ptr() = U_EBADF;
        goto out;
    }

    LARGE_INTEGER zero, cur;
    zero.QuadPart = 0;
    cur.QuadPart = 0;

    if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT)) {
        ucrt_set_errno_from_win32(GetLastError());
        goto out;
    }

    DWORD off_lo = (DWORD)(cur.QuadPart & 0xFFFFFFFFULL);
    DWORD off_hi = (DWORD)((uint64_t)cur.QuadPart >> 32);

    if (mode == U_LK_UNLCK) {
        if (!UnlockFile(h, off_lo, off_hi, (DWORD)nbytes, 0)) {
            ucrt_set_errno_from_win32(GetLastError());
            goto out;
        }

        rc = 0;
        goto out;
    }

    if (mode == U_LK_NBLCK || mode == U_LK_NBRLCK) {
        if (!LockFile(h, off_lo, off_hi, (DWORD)nbytes, 0)) {
            *ucrt_errno_ptr() = U_EACCES;
            goto out;
        }

        rc = 0;
        goto out;
    }

    if (mode == U_LK_LOCK || mode == U_LK_RLCK) {
        for (int tries = 0; tries < 10; tries++) {
            if (LockFile(h, off_lo, off_hi, (DWORD)nbytes, 0)) {
                rc = 0;
                goto out;
            }

            DWORD err = GetLastError();
            if (err != ERROR_LOCK_VIOLATION) {
                ucrt_set_errno_from_win32(err);
                goto out;
            }

            if (tries < 9) {
                Sleep(1000);
            }
        }
        *ucrt_errno_ptr() = U_EDEADLK;
        goto out;
    }

    *ucrt_errno_ptr() = U_EINVAL;

out:
    ReleaseSRWLockExclusive(&g_fds[fd].lock);
    return rc;
}

/* --------------------------------------------------- Filesystem operations */

errno_t __cdecl ucrt_waccess_s(const wchar_t *path, int mode)
{
    if (!path || !path[0] || (mode & ~6) != 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        ucrt_set_errno_from_win32(GetLastError());
        return *ucrt_errno_ptr();
    }

    if ((mode & 2) && (attr & FILE_ATTRIBUTE_READONLY) && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        *ucrt_errno_ptr() = U_EACCES;
        return U_EACCES;
    }

    return 0;
}

int __cdecl ucrt_waccess(const wchar_t *path, int mode)
{
    return (ucrt_waccess_s(path, mode) == 0) ? 0 : -1;
}

int __cdecl ucrt_access(const char *path, int mode)
{
    if (!path) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wpath = ucrt_a2w_alloc(path);
    if (!wpath) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_waccess(wpath, mode);
    ucrt_free(wpath);
    return r;
}

int __cdecl ucrt_wchmod(const wchar_t *path, int pmode)
{
    if (!path || !path[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    if (pmode & U_S_IWRITE) {
        attr &= ~FILE_ATTRIBUTE_READONLY;
    } else {
        attr |= FILE_ATTRIBUTE_READONLY;
    }

    if (!SetFileAttributesW(path, attr)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return 0;
}

int __cdecl ucrt_chmod(const char *path, int pmode)
{
    if (!path) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wpath = ucrt_a2w_alloc(path);
    if (!wpath) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wchmod(wpath, pmode);
    ucrt_free(wpath);
    return r;
}

int __cdecl ucrt_umask(int pmode)
{
    LONG mask = (LONG)(pmode & (U_S_IREAD | U_S_IWRITE));
    return (int)InterlockedExchange(&g_umask, mask);
}

int __cdecl ucrt_wchdir(const wchar_t *dirname)
{
    if (!dirname || !dirname[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (!SetCurrentDirectoryW(dirname)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return 0;
}

int __cdecl ucrt_chdir(const char *dirname)
{
    if (!dirname) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wdir = ucrt_a2w_alloc(dirname);
    if (!wdir) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wchdir(wdir);
    ucrt_free(wdir);
    return r;
}

int __cdecl ucrt_chdrive(int drive)
{
    if (drive < 1 || drive > 26) {
        *ucrt_errno_ptr() = U_EACCES;
        return -1;
    }

    wchar_t path[4];
    path[0] = (wchar_t)(L'A' + (drive - 1));
    path[1] = L':';
    path[2] = 0;
    path[3] = 0;

    if (SetCurrentDirectoryW(path)) {
        return 0;
    }

    path[2] = L'\\';

    if (SetCurrentDirectoryW(path)) {
        return 0;
    }

    ucrt_set_errno_from_win32(GetLastError());
    return -1;
}

int __cdecl ucrt_getdrive(void)
{
    wchar_t buf[UCRT_PATH_MAX];

    DWORD n = GetCurrentDirectoryW(UCRT_PATH_MAX, buf);
    if (n >= 2 && n < UCRT_PATH_MAX) {
        if (buf[1] == L':') {
            wchar_t c = buf[0];
            if (c >= L'A' && c <= L'Z') {
                return (int)(c - L'A' + 1);
            }

            if (c >= L'a' && c <= L'z') {
                return (int)(c - L'a' + 1);
            }
        }

        return 0;
    }

    if (n >= UCRT_PATH_MAX) {
        wchar_t *dyn = (wchar_t *)ucrt_malloc((size_t)n * sizeof(wchar_t));
        if (!dyn) {
            return 0;
        }

        DWORD n2 = GetCurrentDirectoryW(n, dyn);
        int res = 0;

        if (n2 >= 2 && n2 < n && dyn[1] == L':') {
            wchar_t c = dyn[0];
            if (c >= L'A' && c <= L'Z') {
                res = (int)(c - L'A' + 1);
            } else if (c >= L'a' && c <= L'z') {
                res = (int)(c - L'a' + 1);
            }
        }

        ucrt_free(dyn);
        return res;
    }

    return 0;
}

unsigned long __cdecl ucrt_getdrives(void) { return (unsigned long)GetLogicalDrives(); }

wchar_t *__cdecl ucrt_wgetcwd(wchar_t *buf, int maxlen)
{
    DWORD needed = GetCurrentDirectoryW(0, NULL);
    if (needed == 0) {
        ucrt_set_errno_from_win32(GetLastError());
        return NULL;
    }

    if (!buf) {
        size_t alloc_len = (maxlen > 0 && (DWORD)maxlen > needed) ? (size_t)maxlen : (size_t)needed;
        if (alloc_len < 4) {
            alloc_len = 4;
        }

        wchar_t *out = (wchar_t *)ucrt_malloc(alloc_len * sizeof(wchar_t));
        if (!out) {
            *ucrt_errno_ptr() = U_ENOMEM;
            return NULL;
        }

        DWORD n = GetCurrentDirectoryW((DWORD)alloc_len, out);
        if (n == 0 || n >= alloc_len) {
            ucrt_free(out);
            ucrt_set_errno_from_win32(GetLastError());
            return NULL;
        }

        return out;
    }

    if (maxlen <= 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    if (needed > (DWORD)maxlen) {
        *ucrt_errno_ptr() = U_ERANGE;
        return NULL;
    }

    DWORD n = GetCurrentDirectoryW((DWORD)maxlen, buf);
    if (n == 0) {
        ucrt_set_errno_from_win32(GetLastError());
        return NULL;
    }

    if (n >= (DWORD)maxlen) {
        *ucrt_errno_ptr() = U_ERANGE;
        return NULL;
    }

    return buf;
}

char *__cdecl ucrt_getcwd(char *buf, int maxlen)
{
    wchar_t *wdir = ucrt_wgetcwd(NULL, 0);
    if (!wdir) {
        return NULL;
    }

    char *adir = ucrt_w2a_alloc(wdir);
    ucrt_free(wdir);

    if (!adir) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return NULL;
    }

    size_t len = ucrt_strlen(adir) + 1;

    if (!buf) {
        if (maxlen > 0 && (size_t)maxlen > len) {
            char *bigger = (char *)ucrt_malloc((size_t)maxlen);
            if (!bigger) {
                ucrt_free(adir);
                *ucrt_errno_ptr() = U_ENOMEM;
                return NULL;
            }

            ucrt_mcopy(bigger, adir, len);
            ucrt_free(adir);
            return bigger;
        }

        return adir;
    }

    if (maxlen <= 0) {
        ucrt_free(adir);
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    if (len > (size_t)maxlen) {
        ucrt_free(adir);
        *ucrt_errno_ptr() = U_ERANGE;
        return NULL;
    }

    ucrt_mcopy(buf, adir, len);
    ucrt_free(adir);
    return buf;
}

wchar_t *__cdecl ucrt_wgetdcwd(int drive, wchar_t *buf, int maxlen)
{
    if (drive == 0 || drive == ucrt_getdrive()) {
        return ucrt_wgetcwd(buf, maxlen);
    }

    if (drive < 1 || drive > 26) {
        *ucrt_errno_ptr() = U_EACCES;
        return NULL;
    }

    DWORD drives = GetLogicalDrives();
    if (!(drives & (1u << (drive - 1)))) {
        *ucrt_errno_ptr() = U_EACCES;
        return NULL;
    }

    wchar_t spec[4];
    spec[0] = (wchar_t)(L'A' + (drive - 1));
    spec[1] = L':';
    spec[2] = L'.';
    spec[3] = 0;

    DWORD needed = GetFullPathNameW(spec, 0, NULL, NULL);
    wchar_t fallback[4];
    fallback[0] = spec[0];
    fallback[1] = L':';
    fallback[2] = L'\\';
    fallback[3] = 0;

    if (needed == 0) {
        needed = 4;

        if (!buf) {
            size_t alloc_len = (maxlen > 4) ? (size_t)maxlen : 4;

            wchar_t *out = (wchar_t *)ucrt_malloc(alloc_len * sizeof(wchar_t));
            if (!out) {
                *ucrt_errno_ptr() = U_ENOMEM;
                return NULL;
            }

            ucrt_wcscpy(out, fallback);
            return out;
        }

        if (maxlen <= 0) {
            *ucrt_errno_ptr() = U_EINVAL;
            return NULL;
        }

        if (maxlen < 4) {
            *ucrt_errno_ptr() = U_ERANGE;
            return NULL;
        }

        ucrt_wcscpy(buf, fallback);
        return buf;
    }

    if (!buf) {
        size_t alloc_len = (maxlen > 0 && (DWORD)maxlen > needed) ? (size_t)maxlen : (size_t)needed;
        if (alloc_len < 4) {
            alloc_len = 4;
        }

        wchar_t *out = (wchar_t *)ucrt_malloc(alloc_len * sizeof(wchar_t));
        if (!out) {
            *ucrt_errno_ptr() = U_ENOMEM;
            return NULL;
        }

        DWORD n = GetFullPathNameW(spec, (DWORD)alloc_len, out, NULL);
        if (n == 0 || n >= alloc_len) {
            ucrt_wcscpy(out, fallback);
        }

        return out;
    }

    if (maxlen <= 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    if (needed > (DWORD)maxlen) {
        *ucrt_errno_ptr() = U_ERANGE;
        return NULL;
    }

    DWORD n = GetFullPathNameW(spec, (DWORD)maxlen, buf, NULL);
    if (n == 0 || n >= (DWORD)maxlen) {
        if (maxlen < 4) {
            *ucrt_errno_ptr() = U_ERANGE;
            return NULL;
        }

        ucrt_wcscpy(buf, fallback);
    }

    return buf;
}

int __cdecl ucrt_wmkdir(const wchar_t *dirname)
{
    if (!dirname || !dirname[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (!CreateDirectoryW(dirname, NULL)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return 0;
}

int __cdecl ucrt_mkdir(const char *dirname)
{
    if (!dirname) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wdir = ucrt_a2w_alloc(dirname);
    if (!wdir) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wmkdir(wdir);
    ucrt_free(wdir);
    return r;
}

int __cdecl ucrt_wrmdir(const wchar_t *dirname)
{
    if (!dirname || !dirname[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (!RemoveDirectoryW(dirname)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return 0;
}

int __cdecl ucrt_rmdir(const char *dirname)
{
    if (!dirname) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wdir = ucrt_a2w_alloc(dirname);
    if (!wdir) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wrmdir(wdir);
    ucrt_free(wdir);
    return r;
}

int __cdecl ucrt_wunlink(const wchar_t *path)
{
    if (!path || !path[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    DWORD attr = GetFileAttributesW(path);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        *ucrt_errno_ptr() = U_EACCES;
        return -1;
    }

    if (!DeleteFileW(path)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return 0;
}

int __cdecl ucrt_unlink(const char *path)
{
    if (!path) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wpath = ucrt_a2w_alloc(path);
    if (!wpath) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wunlink(wpath);
    ucrt_free(wpath);
    return r;
}

int __cdecl ucrt_wremove(const wchar_t *path) { return ucrt_wunlink(path); }

int __cdecl ucrt_remove(const char *path) { return ucrt_unlink(path); }

int __cdecl ucrt_wrename(const wchar_t *oldname, const wchar_t *newname)
{
    if (!oldname || !newname || !oldname[0] || !newname[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (!MoveFileW(oldname, newname)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return 0;
}

int __cdecl ucrt_rename(const char *oldname, const char *newname)
{
    if (!oldname || !newname) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wold = ucrt_a2w_alloc(oldname);
    if (!wold) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    wchar_t *wnew = ucrt_a2w_alloc(newname);
    if (!wnew) {
        ucrt_free(wold);
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wrename(wold, wnew);
    ucrt_free(wold);
    ucrt_free(wnew);
    return r;
}

/* --------------------------------------------------- Stat */

static int path_is_exec_ext_w(const wchar_t *path)
{
    const wchar_t *dot = NULL;
    for (const wchar_t *p = path; *p; p++) {
        if (*p == L'.') {
            dot = p;
        } else if (*p == L'\\' || *p == L'/') {
            dot = NULL;
        }
    }

    if (!dot) {
        return 0;
    }

    if (ucrt_wcsicmp(dot, L".exe") == 0 || ucrt_wcsicmp(dot, L".cmd") == 0 ||
        ucrt_wcsicmp(dot, L".bat") == 0 || ucrt_wcsicmp(dot, L".com") == 0) {
        return 1;
    }

    return 0;
}

static uint16_t build_stat_mode(DWORD attrs, const wchar_t *path)
{
    uint16_t mode;

    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        mode = U_S_IFDIR | U_S_IREAD | U_S_IWRITE | U_S_IEXEC;
    } else {
        mode = U_S_IFREG | U_S_IREAD;

        if (!(attrs & FILE_ATTRIBUTE_READONLY)) {
            mode |= U_S_IWRITE;
        }

        if (path && path_is_exec_ext_w(path)) {
            mode |= U_S_IEXEC;
        }
    }

    uint16_t perm = (uint16_t)(mode & 0700u);
    mode |= (uint16_t)(perm >> 3) | (uint16_t)(perm >> 6);
    return mode;
}

static uint32_t stat_dev_from_path_w(const wchar_t *path)
{
    if (path) {
        const wchar_t *p = path;
        if (p[0] == L'\\' && p[1] == L'\\' && (p[2] == L'?' || p[2] == L'.') && p[3] == L'\\') {
            p += 4;
        }

        if (p[0] && p[1] == L':') {
            wchar_t c = p[0];
            if (c >= L'A' && c <= L'Z') {
                return (uint32_t)(c - L'A');
            }

            if (c >= L'a' && c <= L'z') {
                return (uint32_t)(c - L'a');
            }
        }
    }

    int d = ucrt_getdrive();
    return (d > 0) ? (uint32_t)(d - 1) : 0u;
}

int __cdecl ucrt_wstat64(const wchar_t *path, UCRT_STAT64 *st)
{
    if (!path || !st) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (!path[0]) {
        *ucrt_errno_ptr() = U_ENOENT;
        return -1;
    }

    const wchar_t *scan = path;
    if (scan[0] == L'\\' && scan[1] == L'\\' && (scan[2] == L'?' || scan[2] == L'.') &&
        scan[3] == L'\\') {
        scan += 4;
    }

    for (const wchar_t *p = scan; *p; p++) {
        if (*p == L'*' || *p == L'?') {
            *ucrt_errno_ptr() = U_ENOENT;
            return -1;
        }
    }

    WIN32_FILE_ATTRIBUTE_DATA fad;

    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    ucrt_mzero(st, sizeof(*st));
    uint32_t dev = stat_dev_from_path_w(path);
    st->st_dev = dev;
    st->st_rdev = dev;
    st->st_ino = 0;
    st->st_mode = build_stat_mode(fad.dwFileAttributes, path);
    st->st_nlink = 1;
    st->st_uid = 0;
    st->st_gid = 0;

    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        st->st_size = 0;
    } else {
        st->st_size = ((int64_t)fad.nFileSizeHigh << 32) | (int64_t)fad.nFileSizeLow;
    }

    st->st_mtime = ucrt_filetime_to_time64(&fad.ftLastWriteTime);
    st->st_atime = ucrt_filetime_to_time64(&fad.ftLastAccessTime);
    st->st_ctime = ucrt_filetime_to_time64(&fad.ftCreationTime);

    if (st->st_atime == 0) {
        st->st_atime = st->st_mtime;
    }

    if (st->st_ctime == 0) {
        st->st_ctime = st->st_mtime;
    }

    return 0;
}

int __cdecl ucrt_stat64(const char *path, UCRT_STAT64 *st)
{
    if (!path || !st) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wpath = ucrt_a2w_alloc(path);
    if (!wpath) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wstat64(wpath, st);
    ucrt_free(wpath);
    return r;
}

static int copy_stat64_to_i32(const UCRT_STAT64 *src, UCRT_STAT64I32 *dst)
{
    if (src->st_size < 0 || src->st_size > LONG_MAX) {
        *ucrt_errno_ptr() = U_EOVERFLOW;
        return -1;
    }

    dst->st_dev = src->st_dev;
    dst->st_ino = src->st_ino;
    dst->st_mode = src->st_mode;
    dst->st_nlink = src->st_nlink;
    dst->st_uid = src->st_uid;
    dst->st_gid = src->st_gid;
    dst->st_rdev = src->st_rdev;
    dst->st_size = (int32_t)src->st_size;
    dst->st_atime = src->st_atime;
    dst->st_mtime = src->st_mtime;
    dst->st_ctime = src->st_ctime;
    return 0;
}

int __cdecl ucrt_wstat64i32(const wchar_t *path, UCRT_STAT64I32 *st)
{
    if (!path || !st) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    UCRT_STAT64 tmp;

    if (ucrt_wstat64(path, &tmp) != 0) {
        return -1;
    }

    return copy_stat64_to_i32(&tmp, st);
}

int __cdecl ucrt_stat64i32(const char *path, UCRT_STAT64I32 *st)
{
    if (!path || !st) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    UCRT_STAT64 tmp;

    if (ucrt_stat64(path, &tmp) != 0) {
        return -1;
    }

    return copy_stat64_to_i32(&tmp, st);
}

int __cdecl ucrt_fstat64(int fd, UCRT_STAT64 *st)
{
    if (!st) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    HANDLE h = INVALID_HANDLE_VALUE;
    if (!fd_snapshot(fd, &h, NULL)) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    ucrt_mzero(st, sizeof(*st));

    DWORD ft = GetFileType(h);
    if (ft == FILE_TYPE_CHAR) {
        st->st_mode = U_S_IFCHR | U_S_IREAD | U_S_IWRITE;
        st->st_nlink = 1;
        st->st_dev = (uint32_t)fd;
        st->st_rdev = (uint32_t)fd;
        return 0;
    }

    if (ft == FILE_TYPE_PIPE) {
        st->st_mode = U_S_IFIFO | U_S_IREAD | U_S_IWRITE;
        st->st_nlink = 1;
        st->st_dev = (uint32_t)fd;
        st->st_rdev = (uint32_t)fd;
        return 0;
    }

    BY_HANDLE_FILE_INFORMATION bhfi;

    if (!GetFileInformationByHandle(h, &bhfi)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    int d = ucrt_getdrive();
    uint32_t dev = (d > 0) ? (uint32_t)(d - 1) : 0u;
    st->st_dev = dev;
    st->st_rdev = dev;
    st->st_ino = 0;
    st->st_mode = build_stat_mode(bhfi.dwFileAttributes, NULL);
    st->st_nlink = (int16_t)(bhfi.nNumberOfLinks ? bhfi.nNumberOfLinks : 1);
    st->st_size = ((int64_t)bhfi.nFileSizeHigh << 32) | (int64_t)bhfi.nFileSizeLow;
    st->st_mtime = ucrt_filetime_to_time64(&bhfi.ftLastWriteTime);
    st->st_atime = ucrt_filetime_to_time64(&bhfi.ftLastAccessTime);
    st->st_ctime = ucrt_filetime_to_time64(&bhfi.ftCreationTime);

    if (st->st_atime == 0) {
        st->st_atime = st->st_mtime;
    }

    if (st->st_ctime == 0) {
        st->st_ctime = st->st_mtime;
    }

    return 0;
}

int __cdecl ucrt_fstat64i32(int fd, UCRT_STAT64I32 *st)
{
    if (!st) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    UCRT_STAT64 tmp;

    if (ucrt_fstat64(fd, &tmp) != 0) {
        return -1;
    }

    return copy_stat64_to_i32(&tmp, st);
}

/* --------------------------------------------------- FindFirst / FindNext / FindClose */

static uint32_t map_find_attrib(DWORD attr)
{
    uint32_t r = 0;

    if (attr & FILE_ATTRIBUTE_READONLY) {
        r |= U_A_RDONLY;
    }

    if (attr & FILE_ATTRIBUTE_HIDDEN) {
        r |= U_A_HIDDEN;
    }

    if (attr & FILE_ATTRIBUTE_SYSTEM) {
        r |= U_A_SYSTEM;
    }

    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        r |= U_A_SUBDIR;
    }

    if (attr & FILE_ATTRIBUTE_ARCHIVE) {
        r |= U_A_ARCH;
    }

    return r;
}

static void wname_to_aname(const wchar_t *src, char *dst, int dst_size)
{
    if (dst_size <= 0) {
        return;
    }

    int n = WideCharToMultiByte(CP_ACP, 0, src, -1, dst, dst_size, NULL, NULL);
    if (n <= 0) {
        int i = 0;
        while (i < dst_size - 1 && src[i]) {
            dst[i] = (src[i] < 0x80) ? (char)src[i] : '?';
            i++;
        }
        dst[i] = '\0';
    } else {
        dst[dst_size - 1] = '\0';
    }
}

static void fill_find64_w(const WIN32_FIND_DATAW *wfd, UCRT_FINDDATA64_W *fi)
{
    fi->attrib = map_find_attrib(wfd->dwFileAttributes);
    fi->time_create = ucrt_filetime_to_time64(&wfd->ftCreationTime);
    fi->time_access = ucrt_filetime_to_time64(&wfd->ftLastAccessTime);
    fi->time_write = ucrt_filetime_to_time64(&wfd->ftLastWriteTime);
    fi->size = ((int64_t)wfd->nFileSizeHigh << 32) | (int64_t)wfd->nFileSizeLow;
    size_t i = 0;
    while (i < UCRT_PATH_MAX - 1 && wfd->cFileName[i]) {
        fi->name[i] = wfd->cFileName[i];
        i++;
    }
    fi->name[i] = 0;
}

static void fill_find64i32_w(const WIN32_FIND_DATAW *wfd, UCRT_FINDDATA64I32_W *fi)
{
    fi->attrib = map_find_attrib(wfd->dwFileAttributes);
    fi->time_create = ucrt_filetime_to_time64(&wfd->ftCreationTime);
    fi->time_access = ucrt_filetime_to_time64(&wfd->ftLastAccessTime);
    fi->time_write = ucrt_filetime_to_time64(&wfd->ftLastWriteTime);
    fi->size = wfd->nFileSizeLow;
    size_t i = 0;
    while (i < UCRT_PATH_MAX - 1 && wfd->cFileName[i]) {
        fi->name[i] = wfd->cFileName[i];
        i++;
    }
    fi->name[i] = 0;
}

static void fill_find64_a(const WIN32_FIND_DATAW *wfd, UCRT_FINDDATA64_A *fi)
{
    fi->attrib = map_find_attrib(wfd->dwFileAttributes);
    fi->time_create = ucrt_filetime_to_time64(&wfd->ftCreationTime);
    fi->time_access = ucrt_filetime_to_time64(&wfd->ftLastAccessTime);
    fi->time_write = ucrt_filetime_to_time64(&wfd->ftLastWriteTime);
    fi->size = ((int64_t)wfd->nFileSizeHigh << 32) | (int64_t)wfd->nFileSizeLow;
    wname_to_aname(wfd->cFileName, fi->name, UCRT_PATH_MAX);
}

static void fill_find64i32_a(const WIN32_FIND_DATAW *wfd, UCRT_FINDDATA64I32_A *fi)
{
    fi->attrib = map_find_attrib(wfd->dwFileAttributes);
    fi->time_create = ucrt_filetime_to_time64(&wfd->ftCreationTime);
    fi->time_access = ucrt_filetime_to_time64(&wfd->ftLastAccessTime);
    fi->time_write = ucrt_filetime_to_time64(&wfd->ftLastWriteTime);
    fi->size = wfd->nFileSizeLow;
    wname_to_aname(wfd->cFileName, fi->name, UCRT_PATH_MAX);
}

static void set_find_errno(DWORD err)
{
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || err == ERROR_NO_MORE_FILES) {
        *ucrt_errno_ptr() = U_ENOENT;
    } else {
        ucrt_set_errno_from_win32(err);
    }
}

intptr_t __cdecl ucrt_wfindfirst64(const wchar_t *filespec, UCRT_FINDDATA64_W *fi)
{
    if (!filespec || !fi) {
        *ucrt_errno_ptr() = U_EINVAL;
        return (intptr_t)-1;
    }

    WIN32_FIND_DATAW wfd;

    HANDLE h = FindFirstFileW(filespec, &wfd);
    if (h == INVALID_HANDLE_VALUE) {
        set_find_errno(GetLastError());
        return (intptr_t)-1;
    }

    fill_find64_w(&wfd, fi);
    return (intptr_t)h;
}

int __cdecl ucrt_wfindnext64(intptr_t handle, UCRT_FINDDATA64_W *fi)
{
    if (handle == (intptr_t)-1 || handle == 0 || !fi) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    WIN32_FIND_DATAW wfd;

    if (!FindNextFileW((HANDLE)handle, &wfd)) {
        set_find_errno(GetLastError());
        return -1;
    }

    fill_find64_w(&wfd, fi);
    return 0;
}

intptr_t __cdecl ucrt_wfindfirst64i32(const wchar_t *filespec, UCRT_FINDDATA64I32_W *fi)
{
    if (!filespec || !fi) {
        *ucrt_errno_ptr() = U_EINVAL;
        return (intptr_t)-1;
    }

    WIN32_FIND_DATAW wfd;

    HANDLE h = FindFirstFileW(filespec, &wfd);
    if (h == INVALID_HANDLE_VALUE) {
        set_find_errno(GetLastError());
        return (intptr_t)-1;
    }

    fill_find64i32_w(&wfd, fi);
    return (intptr_t)h;
}

int __cdecl ucrt_wfindnext64i32(intptr_t handle, UCRT_FINDDATA64I32_W *fi)
{
    if (handle == (intptr_t)-1 || handle == 0 || !fi) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    WIN32_FIND_DATAW wfd;

    if (!FindNextFileW((HANDLE)handle, &wfd)) {
        set_find_errno(GetLastError());
        return -1;
    }

    fill_find64i32_w(&wfd, fi);
    return 0;
}

intptr_t __cdecl ucrt_findfirst64(const char *filespec, UCRT_FINDDATA64_A *fi)
{
    if (!filespec || !fi) {
        *ucrt_errno_ptr() = U_EINVAL;
        return (intptr_t)-1;
    }

    wchar_t *wspec = ucrt_a2w_alloc(filespec);
    if (!wspec) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return (intptr_t)-1;
    }

    WIN32_FIND_DATAW wfd;
    HANDLE h = FindFirstFileW(wspec, &wfd);
    DWORD err = (h == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
    ucrt_free(wspec);

    if (h == INVALID_HANDLE_VALUE) {
        set_find_errno(err);
        return (intptr_t)-1;
    }

    fill_find64_a(&wfd, fi);
    return (intptr_t)h;
}

int __cdecl ucrt_findnext64(intptr_t handle, UCRT_FINDDATA64_A *fi)
{
    if (handle == (intptr_t)-1 || handle == 0 || !fi) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    WIN32_FIND_DATAW wfd;

    if (!FindNextFileW((HANDLE)handle, &wfd)) {
        set_find_errno(GetLastError());
        return -1;
    }

    fill_find64_a(&wfd, fi);
    return 0;
}

intptr_t __cdecl ucrt_findfirst64i32(const char *filespec, UCRT_FINDDATA64I32_A *fi)
{
    if (!filespec || !fi) {
        *ucrt_errno_ptr() = U_EINVAL;
        return (intptr_t)-1;
    }

    wchar_t *wspec = ucrt_a2w_alloc(filespec);
    if (!wspec) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return (intptr_t)-1;
    }

    WIN32_FIND_DATAW wfd;
    HANDLE h = FindFirstFileW(wspec, &wfd);
    DWORD err = (h == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
    ucrt_free(wspec);

    if (h == INVALID_HANDLE_VALUE) {
        set_find_errno(err);
        return (intptr_t)-1;
    }

    fill_find64i32_a(&wfd, fi);
    return (intptr_t)h;
}

int __cdecl ucrt_findnext64i32(intptr_t handle, UCRT_FINDDATA64I32_A *fi)
{
    if (handle == (intptr_t)-1 || handle == 0 || !fi) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    WIN32_FIND_DATAW wfd;

    if (!FindNextFileW((HANDLE)handle, &wfd)) {
        set_find_errno(GetLastError());
        return -1;
    }

    fill_find64i32_a(&wfd, fi);
    return 0;
}

int __cdecl ucrt_findclose(intptr_t handle)
{
    if (handle == (intptr_t)-1 || handle == 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (!FindClose((HANDLE)handle)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return 0;
}

/* --------------------------------------------------- Path helpers */

wchar_t *__cdecl ucrt_wfullpath(wchar_t *absPath, const wchar_t *relPath, size_t maxLength)
{
    if (!relPath || !relPath[0]) {
        return ucrt_wgetcwd(absPath, (int)maxLength);
    }

    DWORD needed = GetFullPathNameW(relPath, 0, NULL, NULL);
    if (needed == 0) {
        ucrt_set_errno_from_win32(GetLastError());
        return NULL;
    }

    if (!absPath) {
        size_t alloc_len = (maxLength > (size_t)needed) ? maxLength : (size_t)needed;

        wchar_t *out = (wchar_t *)ucrt_malloc(alloc_len * sizeof(wchar_t));
        if (!out) {
            *ucrt_errno_ptr() = U_ENOMEM;
            return NULL;
        }

        DWORD n = GetFullPathNameW(relPath, (DWORD)alloc_len, out, NULL);
        if (n == 0 || n >= alloc_len) {
            ucrt_free(out);
            ucrt_set_errno_from_win32(GetLastError());
            return NULL;
        }

        return out;
    }

    if (maxLength == 0 || (size_t)needed > maxLength) {
        *ucrt_errno_ptr() = U_ERANGE;
        return NULL;
    }

    DWORD n = GetFullPathNameW(relPath, (DWORD)maxLength, absPath, NULL);
    if (n == 0) {
        ucrt_set_errno_from_win32(GetLastError());
        return NULL;
    }

    if (n >= maxLength) {
        *ucrt_errno_ptr() = U_ERANGE;
        return NULL;
    }

    return absPath;
}

char *__cdecl ucrt_fullpath(char *absPath, const char *relPath, size_t maxLength)
{
    if (!relPath || !relPath[0]) {
        return ucrt_getcwd(absPath, (int)maxLength);
    }

    wchar_t *wrel = ucrt_a2w_alloc(relPath);
    if (!wrel) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return NULL;
    }

    wchar_t *wabs = ucrt_wfullpath(NULL, wrel, 0);
    ucrt_free(wrel);

    if (!wabs) {
        return NULL;
    }

    char *aabs = ucrt_w2a_alloc(wabs);
    ucrt_free(wabs);

    if (!aabs) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return NULL;
    }

    size_t len = ucrt_strlen(aabs) + 1;

    if (!absPath) {
        if (maxLength > len) {
            char *bigger = (char *)ucrt_malloc(maxLength);
            if (!bigger) {
                ucrt_free(aabs);
                *ucrt_errno_ptr() = U_ENOMEM;
                return NULL;
            }

            ucrt_mcopy(bigger, aabs, len);
            ucrt_free(aabs);
            return bigger;
        }

        return aabs;
    }

    if (maxLength == 0 || len > maxLength) {
        ucrt_free(aabs);
        *ucrt_errno_ptr() = U_ERANGE;
        return NULL;
    }

    ucrt_mcopy(absPath, aabs, len);
    ucrt_free(aabs);
    return absPath;
}

errno_t __cdecl ucrt_splitpath_s(const char *path, char *drive, size_t driveLen, char *dir,
                                 size_t dirLen, char *fname, size_t fnameLen, char *ext,
                                 size_t extLen)
{
    if (!path || (drive == NULL && driveLen != 0) || (drive != NULL && driveLen == 0) ||
        (dir == NULL && dirLen != 0) || (dir != NULL && dirLen == 0) ||
        (fname == NULL && fnameLen != 0) || (fname != NULL && fnameLen == 0) ||
        (ext == NULL && extLen != 0) || (ext != NULL && extLen == 0)) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    const char *p = path;
    const char *drv_s = p;
    size_t drv_n = 0;

    if (p[0] && p[1] == ':') {
        drv_n = 2;
        p += 2;
    }

    const char *last_slash = NULL;
    for (const char *q = p; *q; q++) {
        if (*q == '\\' || *q == '/') {
            last_slash = q;
        }
    }

    const char *dir_s = p;
    size_t dir_n = 0;
    const char *name_s = p;

    if (last_slash) {
        dir_n = (size_t)(last_slash - p) + 1;
        name_s = last_slash + 1;
    }

    const char *last_dot = NULL;
    const char *end_p = name_s;
    while (*end_p) {
        if (*end_p == '.') {
            last_dot = end_p;
        }

        end_p++;
    }

    const char *fn_s = name_s;
    size_t fn_n = 0;
    const char *ex_s = end_p;
    size_t ex_n = 0;

    if (last_dot) {
        fn_n = (size_t)(last_dot - name_s);
        ex_s = last_dot;
        ex_n = (size_t)(end_p - last_dot);
    } else {
        fn_n = (size_t)(end_p - name_s);
    }

    if ((drive && drv_n + 1 > driveLen) || (dir && dir_n + 1 > dirLen) ||
        (fname && fn_n + 1 > fnameLen) || (ext && ex_n + 1 > extLen)) {
        if (drive) {
            drive[0] = '\0';
        }

        if (dir) {
            dir[0] = '\0';
        }

        if (fname) {
            fname[0] = '\0';
        }

        if (ext) {
            ext[0] = '\0';
        }

        *ucrt_errno_ptr() = U_ERANGE;
        return U_ERANGE;
    }

    if (drive) {
        ucrt_mcopy(drive, drv_s, drv_n);
        drive[drv_n] = '\0';
    }

    if (dir) {
        ucrt_mcopy(dir, dir_s, dir_n);
        dir[dir_n] = '\0';
    }

    if (fname) {
        ucrt_mcopy(fname, fn_s, fn_n);
        fname[fn_n] = '\0';
    }

    if (ext) {
        ucrt_mcopy(ext, ex_s, ex_n);
        ext[ex_n] = '\0';
    }

    return 0;
}

void __cdecl ucrt_splitpath(const char *path, char *drive, char *dir, char *fname, char *ext)
{
    if (!path) {
        return;
    }

    const char *p = path;
    const char *drv_s = p;
    size_t drv_n = 0;

    if (p[0] && p[1] == ':') {
        drv_n = 2;
        p += 2;
    }

    const char *last_slash = NULL;
    for (const char *q = p; *q; q++) {
        if (*q == '\\' || *q == '/') {
            last_slash = q;
        }
    }

    const char *dir_s = p;
    size_t dir_n = 0;
    const char *name_s = p;

    if (last_slash) {
        dir_n = (size_t)(last_slash - p) + 1;
        name_s = last_slash + 1;
    }

    const char *last_dot = NULL;
    const char *end_p = name_s;
    while (*end_p) {
        if (*end_p == '.') {
            last_dot = end_p;
        }

        end_p++;
    }

    const char *fn_s = name_s;
    size_t fn_n = 0;
    const char *ex_s = end_p;
    size_t ex_n = 0;

    if (last_dot) {
        fn_n = (size_t)(last_dot - name_s);
        ex_s = last_dot;
        ex_n = (size_t)(end_p - last_dot);
    } else {
        fn_n = (size_t)(end_p - name_s);
    }

    if (drive) {
        size_t n = (drv_n > _MAX_DRIVE - 1) ? (_MAX_DRIVE - 1) : drv_n;
        ucrt_mcopy(drive, drv_s, n);
        drive[n] = '\0';
    }

    if (dir) {
        size_t n = (dir_n > _MAX_DIR - 1) ? (_MAX_DIR - 1) : dir_n;
        ucrt_mcopy(dir, dir_s, n);
        dir[n] = '\0';
    }

    if (fname) {
        size_t n = (fn_n > _MAX_FNAME - 1) ? (_MAX_FNAME - 1) : fn_n;
        ucrt_mcopy(fname, fn_s, n);
        fname[n] = '\0';
    }

    if (ext) {
        size_t n = (ex_n > _MAX_EXT - 1) ? (_MAX_EXT - 1) : ex_n;
        ucrt_mcopy(ext, ex_s, n);
        ext[n] = '\0';
    }
}

errno_t __cdecl ucrt_wsplitpath_s(const wchar_t *path, wchar_t *drive, size_t driveLen,
                                  wchar_t *dir, size_t dirLen, wchar_t *fname, size_t fnameLen,
                                  wchar_t *ext, size_t extLen)
{
    if (!path || (drive == NULL && driveLen != 0) || (drive != NULL && driveLen == 0) ||
        (dir == NULL && dirLen != 0) || (dir != NULL && dirLen == 0) ||
        (fname == NULL && fnameLen != 0) || (fname != NULL && fnameLen == 0) ||
        (ext == NULL && extLen != 0) || (ext != NULL && extLen == 0)) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    const wchar_t *p = path;
    const wchar_t *drv_s = p;
    size_t drv_n = 0;

    if (p[0] && p[1] == L':') {
        drv_n = 2;
        p += 2;
    }

    const wchar_t *last_slash = NULL;
    for (const wchar_t *q = p; *q; q++) {
        if (*q == L'\\' || *q == L'/') {
            last_slash = q;
        }
    }

    const wchar_t *dir_s = p;
    size_t dir_n = 0;
    const wchar_t *name_s = p;

    if (last_slash) {
        dir_n = (size_t)(last_slash - p) + 1;
        name_s = last_slash + 1;
    }

    const wchar_t *last_dot = NULL;
    const wchar_t *end_p = name_s;
    while (*end_p) {
        if (*end_p == L'.') {
            last_dot = end_p;
        }

        end_p++;
    }

    const wchar_t *fn_s = name_s;
    size_t fn_n = 0;
    const wchar_t *ex_s = end_p;
    size_t ex_n = 0;

    if (last_dot) {
        fn_n = (size_t)(last_dot - name_s);
        ex_s = last_dot;
        ex_n = (size_t)(end_p - last_dot);
    } else {
        fn_n = (size_t)(end_p - name_s);
    }

    if ((drive && drv_n + 1 > driveLen) || (dir && dir_n + 1 > dirLen) ||
        (fname && fn_n + 1 > fnameLen) || (ext && ex_n + 1 > extLen)) {
        if (drive) {
            drive[0] = 0;
        }

        if (dir) {
            dir[0] = 0;
        }

        if (fname) {
            fname[0] = 0;
        }

        if (ext) {
            ext[0] = 0;
        }

        *ucrt_errno_ptr() = U_ERANGE;
        return U_ERANGE;
    }

    if (drive) {
        ucrt_mcopy(drive, drv_s, drv_n * sizeof(wchar_t));
        drive[drv_n] = 0;
    }

    if (dir) {
        ucrt_mcopy(dir, dir_s, dir_n * sizeof(wchar_t));
        dir[dir_n] = 0;
    }

    if (fname) {
        ucrt_mcopy(fname, fn_s, fn_n * sizeof(wchar_t));
        fname[fn_n] = 0;
    }

    if (ext) {
        ucrt_mcopy(ext, ex_s, ex_n * sizeof(wchar_t));
        ext[ex_n] = 0;
    }

    return 0;
}

errno_t __cdecl ucrt_makepath_s(char *path, size_t pathLen, const char *drive, const char *dir,
                                const char *fname, const char *ext)
{
    if (!path || pathLen == 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    size_t pos = 0;

    if (drive && drive[0]) {
        if (pos + 2 >= pathLen) {
            goto range_err;
        }

        path[pos++] = drive[0];
        path[pos++] = ':';
    }

    if (dir && dir[0]) {
        size_t n = ucrt_strlen(dir);

        int need_sep = (dir[n - 1] != '\\' && dir[n - 1] != '/');
        if (pos + n + (size_t)need_sep >= pathLen) {
            goto range_err;
        }

        ucrt_mcopy(path + pos, dir, n);
        pos += n;

        if (need_sep) {
            path[pos++] = '\\';
        }
    }

    if (fname && fname[0]) {
        size_t n = ucrt_strlen(fname);
        if (pos + n >= pathLen) {
            goto range_err;
        }

        ucrt_mcopy(path + pos, fname, n);
        pos += n;
    }

    if (ext && ext[0]) {
        int need_dot = (ext[0] != '.');

        size_t n = ucrt_strlen(ext);
        if (pos + (size_t)need_dot + n >= pathLen) {
            goto range_err;
        }

        if (need_dot) {
            path[pos++] = '.';
        }

        ucrt_mcopy(path + pos, ext, n);
        pos += n;
    }

    path[pos] = '\0';
    return 0;

range_err:
    path[0] = '\0';
    *ucrt_errno_ptr() = U_ERANGE;
    return U_ERANGE;
}

void __cdecl ucrt_makepath(char *path, const char *drive, const char *dir, const char *fname,
                           const char *ext)
{
    if (!path) {
        return;
    }

    ucrt_makepath_s(path, UNICODE_STRING_MAX_CHARS + 1, drive, dir, fname, ext);
}

errno_t __cdecl ucrt_wmakepath_s(wchar_t *path, size_t pathLen, const wchar_t *drive,
                                 const wchar_t *dir, const wchar_t *fname, const wchar_t *ext)
{
    if (!path || pathLen == 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    size_t pos = 0;

    if (drive && drive[0]) {
        if (pos + 2 >= pathLen) {
            goto range_err;
        }

        path[pos++] = drive[0];
        path[pos++] = L':';
    }

    if (dir && dir[0]) {
        size_t n = ucrt_wcslen(dir);

        int need_sep = (dir[n - 1] != L'\\' && dir[n - 1] != L'/');
        if (pos + n + (size_t)need_sep >= pathLen) {
            goto range_err;
        }

        ucrt_mcopy(path + pos, dir, n * sizeof(wchar_t));
        pos += n;

        if (need_sep) {
            path[pos++] = L'\\';
        }
    }

    if (fname && fname[0]) {
        size_t n = ucrt_wcslen(fname);
        if (pos + n >= pathLen) {
            goto range_err;
        }

        ucrt_mcopy(path + pos, fname, n * sizeof(wchar_t));
        pos += n;
    }

    if (ext && ext[0]) {
        int need_dot = (ext[0] != L'.');

        size_t n = ucrt_wcslen(ext);
        if (pos + (size_t)need_dot + n >= pathLen) {
            goto range_err;
        }

        if (need_dot) {
            path[pos++] = L'.';
        }

        ucrt_mcopy(path + pos, ext, n * sizeof(wchar_t));
        pos += n;
    }

    path[pos] = 0;
    return 0;

range_err:
    path[0] = 0;
    *ucrt_errno_ptr() = U_ERANGE;
    return U_ERANGE;
}

void __cdecl ucrt_wsearchenv(const wchar_t *filename, const wchar_t *varname, wchar_t *pathname)
{
    if (!pathname) {
        return;
    }

    pathname[0] = 0;

    if (!filename || !filename[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return;
    }

    if (GetFileAttributesW(filename) != INVALID_FILE_ATTRIBUTES) {
        if (!ucrt_wfullpath(pathname, filename, UCRT_PATH_MAX)) {
            size_t n = ucrt_wcsnlen(filename, UCRT_PATH_MAX - 1);
            ucrt_mcopy(pathname, filename, n * sizeof(wchar_t));
            pathname[n] = 0;
        }

        return;
    }

    if (!varname || !varname[0]) {
        *ucrt_errno_ptr() = U_ENOENT;
        return;
    }

    DWORD needed = GetEnvironmentVariableW(varname, NULL, 0);
    if (needed == 0) {
        *ucrt_errno_ptr() = U_ENOENT;
        return;
    }

    wchar_t *env = (wchar_t *)ucrt_malloc((size_t)needed * sizeof(wchar_t));
    if (!env) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return;
    }

    DWORD got = GetEnvironmentVariableW(varname, env, needed);
    if (got == 0 || got >= needed) {
        ucrt_free(env);
        *ucrt_errno_ptr() = U_ENOENT;
        return;
    }

    size_t fn_len = ucrt_wcslen(filename);
    wchar_t cand[UCRT_PATH_MAX];
    const wchar_t *p = env;
    while (*p) {
        while (*p == L';') {
            p++;
        }

        if (!*p) {
            break;
        }

        const wchar_t *start = p;
        while (*p && *p != L';') {
            p++;
        }

        const wchar_t *end = p;
        if (end > start && *start == L'"') {
            start++;
        }

        if (end > start && end[-1] == L'"') {
            end--;
        }

        size_t dlen = (size_t)(end - start);
        if (dlen == 0) {
            continue;
        }

        int need_sep = (start[dlen - 1] != L'\\' && start[dlen - 1] != L'/');
        if (dlen + (size_t)need_sep + fn_len + 1 <= UCRT_PATH_MAX) {
            ucrt_mcopy(cand, start, dlen * sizeof(wchar_t));
            size_t pos = dlen;

            if (need_sep) {
                cand[pos++] = L'\\';
            }

            ucrt_mcopy(cand + pos, filename, fn_len * sizeof(wchar_t));
            cand[pos + fn_len] = 0;

            if (GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES) {
                ucrt_wcscpy(pathname, cand);
                ucrt_free(env);
                return;
            }
        }
    }

    ucrt_free(env);
    pathname[0] = 0;
    *ucrt_errno_ptr() = U_ENOENT;
}

/* --------------------------------------------------- Utime & Mktemp */

int __cdecl ucrt_futime64(int fd, UCRT_UTIMBUF64 *times)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!fd_snapshot(fd, &h, NULL)) {
        *ucrt_errno_ptr() = U_EBADF;
        return -1;
    }

    FILETIME ft_acc, ft_mod;

    if (!times) {
        GetSystemTimeAsFileTime(&ft_acc);
        ft_mod = ft_acc;
    } else {
        if (times->actime < 0 || times->modtime < 0) {
            *ucrt_errno_ptr() = U_EINVAL;
            return -1;
        }

        ucrt_time64_to_filetime(times->actime, &ft_acc);
        ucrt_time64_to_filetime(times->modtime, &ft_mod);
    }

    if (!SetFileTime(h, NULL, &ft_acc, &ft_mod)) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    return 0;
}

int __cdecl ucrt_wutime64(const wchar_t *filename, UCRT_UTIMBUF64 *times)
{
    if (!filename || !filename[0]) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    FILETIME ft_acc, ft_mod;

    if (!times) {
        GetSystemTimeAsFileTime(&ft_acc);
        ft_mod = ft_acc;
    } else {
        if (times->actime < 0 || times->modtime < 0) {
            *ucrt_errno_ptr() = U_EINVAL;
            return -1;
        }

        ucrt_time64_to_filetime(times->actime, &ft_acc);
        ucrt_time64_to_filetime(times->modtime, &ft_mod);
    }

    HANDLE h = CreateFileW(filename, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        ucrt_set_errno_from_win32(GetLastError());
        return -1;
    }

    BOOL ok = SetFileTime(h, NULL, &ft_acc, &ft_mod);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);

    if (!ok) {
        ucrt_set_errno_from_win32(err);
        return -1;
    }

    return 0;
}

int __cdecl ucrt_utime64(const char *filename, UCRT_UTIMBUF64 *times)
{
    if (!filename) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t *wname = ucrt_a2w_alloc(filename);
    if (!wname) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int r = ucrt_wutime64(wname, times);
    ucrt_free(wname);
    return r;
}

char *__cdecl ucrt_mktemp(char *template_str)
{
    if (!template_str) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    size_t len = ucrt_strlen(template_str);
    if (len < 6) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    char *tail = template_str + (len - 6);
    for (int i = 0; i < 6; i++) {
        if (tail[i] != 'X') {
            *ucrt_errno_ptr() = U_EINVAL;
            return NULL;
        }
    }

    DWORD pid = GetCurrentProcessId() % 100000u;
    tail[5] = (char)('0' + (pid % 10));
    pid /= 10;
    tail[4] = (char)('0' + (pid % 10));
    pid /= 10;
    tail[3] = (char)('0' + (pid % 10));
    pid /= 10;
    tail[2] = (char)('0' + (pid % 10));
    pid /= 10;
    tail[1] = (char)('0' + (pid % 10));

    for (char ch = 'a'; ch <= 'z'; ch++) {
        tail[0] = ch;

        if (ucrt_access(template_str, 0) != 0) {
            return template_str;
        }
    }

    *ucrt_errno_ptr() = U_EEXIST;
    return NULL;
}

/* --------------------------------------------------- Console I/O (<conio.h>) */

static int con_write_wstr(const wchar_t *str, size_t len)
{
    if (len == 0) {
        return 0;
    }

    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hout == INVALID_HANDLE_VALUE || hout == NULL) {
        return -1;
    }

    DWORD written = 0;
    if (WriteConsoleW(hout, str, (DWORD)len, &written, NULL)) {
        return 0;
    }

    /* Fallback when stdout is redirected to a file or pipe */
    int need = WideCharToMultiByte(CP_ACP, 0, str, (int)len, NULL, 0, NULL, NULL);
    if (need <= 0) {
        char stack_a[256];
        size_t pos = 0;
        while (pos < len) {
            size_t chunk = (len - pos > sizeof(stack_a)) ? sizeof(stack_a) : (len - pos);
            for (size_t i = 0; i < chunk; i++) {
                stack_a[i] = (str[pos + i] < 0x80) ? (char)str[pos + i] : '?';
            }

            if (!WriteFile(hout, stack_a, (DWORD)chunk, &written, NULL)) {
                return -1;
            }

            pos += chunk;
        }
        return 0;
    }

    char *abuf = (char *)ucrt_malloc((size_t)need);
    if (!abuf) {
        return -1;
    }

    int got = WideCharToMultiByte(CP_ACP, 0, str, (int)len, abuf, need, NULL, NULL);
    BOOL ok = (got > 0) ? WriteFile(hout, abuf, (DWORD)got, &written, NULL) : FALSE;
    ucrt_free(abuf);
    return ok ? 0 : -1;
}

int __cdecl ucrt_putch(int c)
{
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hout == INVALID_HANDLE_VALUE || hout == NULL) {
        return UCRT_EOF;
    }

    char ch = (char)c;

    DWORD written = 0;
    if (!WriteConsoleA(hout, &ch, 1, &written, NULL)) {
        if (!WriteFile(hout, &ch, 1, &written, NULL) || written == 0) {
            return UCRT_EOF;
        }
    }

    return (unsigned char)ch;
}

ucrt_wint_t __cdecl ucrt_putwch(wchar_t c)
{
    if (con_write_wstr(&c, 1) != 0) {
        return UCRT_WEOF;
    }

    return (ucrt_wint_t)c;
}

int __cdecl ucrt_cputws(const wchar_t *str)
{
    if (!str) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    return con_write_wstr(str, ucrt_wcslen(str));
}

int __cdecl ucrt_ungetch(int c)
{
    if (c == UCRT_EOF) {
        return UCRT_EOF;
    }

    AcquireSRWLockExclusive(&g_con_lock);

    if (g_con_unget >= 0) {
        ReleaseSRWLockExclusive(&g_con_lock);
        return UCRT_EOF;
    }

    g_con_unget = c & 0xFF;
    ReleaseSRWLockExclusive(&g_con_lock);
    return c & 0xFF;
}

ucrt_wint_t __cdecl ucrt_ungetwch(ucrt_wint_t c)
{
    if (c == UCRT_WEOF) {
        return UCRT_WEOF;
    }

    AcquireSRWLockExclusive(&g_con_lock);

    if (g_con_ungetw >= 0) {
        ReleaseSRWLockExclusive(&g_con_lock);
        return UCRT_WEOF;
    }

    g_con_ungetw = (int)c;
    ReleaseSRWLockExclusive(&g_con_lock);
    return c;
}

static ucrt_wint_t con_read_key_w(int echo)
{
    AcquireSRWLockExclusive(&g_con_lock);

    if (g_con_ungetw >= 0) {
        ucrt_wint_t wc = (ucrt_wint_t)g_con_ungetw;
        g_con_ungetw = -1;
        ReleaseSRWLockExclusive(&g_con_lock);

        if (echo) {
            ucrt_putwch((wchar_t)wc);
        }

        return wc;
    }

    ReleaseSRWLockExclusive(&g_con_lock);

    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    if (hin == INVALID_HANDLE_VALUE || hin == NULL) {
        return UCRT_WEOF;
    }

    for (;;) {
        INPUT_RECORD ir;

        DWORD nread = 0;
        if (!ReadConsoleInputW(hin, &ir, 1, &nread) || nread == 0) {
            unsigned char b = 0;

            DWORD got = 0;
            if (!ReadFile(hin, &b, 1, &got, NULL) || got == 0) {
                return UCRT_WEOF;
            }

            wchar_t wc = (wchar_t)b;

            if (echo) {
                ucrt_putwch(wc);
            }

            return (ucrt_wint_t)wc;
        }

        if (ir.EventType == KEY_EVENT && ir.Event.KeyEvent.bKeyDown) {
            wchar_t wc = ir.Event.KeyEvent.uChar.UnicodeChar;
            if (wc != 0) {
                if (echo) {
                    ucrt_putwch(wc);
                }

                return (ucrt_wint_t)wc;
            }
        }
    }
}

ucrt_wint_t __cdecl ucrt_getwch(void) { return con_read_key_w(0); }

ucrt_wint_t __cdecl ucrt_getwche(void) { return con_read_key_w(1); }

int __cdecl ucrt_getch(void)
{
    AcquireSRWLockExclusive(&g_con_lock);

    if (g_con_unget >= 0) {
        int c = g_con_unget;
        g_con_unget = -1;
        ReleaseSRWLockExclusive(&g_con_lock);
        return c;
    }

    ReleaseSRWLockExclusive(&g_con_lock);

    ucrt_wint_t wc = con_read_key_w(0);
    if (wc == UCRT_WEOF) {
        return UCRT_EOF;
    }

    return (int)(wc & 0xFF);
}

int __cdecl ucrt_getche(void)
{
    AcquireSRWLockExclusive(&g_con_lock);

    if (g_con_unget >= 0) {
        int c = g_con_unget;
        g_con_unget = -1;
        ReleaseSRWLockExclusive(&g_con_lock);
        ucrt_putch(c);
        return c;
    }

    ReleaseSRWLockExclusive(&g_con_lock);

    ucrt_wint_t wc = con_read_key_w(1);
    if (wc == UCRT_WEOF) {
        return UCRT_EOF;
    }

    return (int)(wc & 0xFF);
}

int __cdecl ucrt_kbhit(void)
{
    AcquireSRWLockShared(&g_con_lock);
    int has_unget = (g_con_unget >= 0 || g_con_ungetw >= 0);
    ReleaseSRWLockShared(&g_con_lock);

    if (has_unget) {
        return 1;
    }

    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    if (hin == INVALID_HANDLE_VALUE || hin == NULL) {
        return 0;
    }

    DWORD count = 0;
    if (!GetNumberOfConsoleInputEvents(hin, &count) || count == 0) {
        return 0;
    }

    INPUT_RECORD recs[32];
    DWORD to_peek = (count > 32) ? 32 : count;

    DWORD got = 0;
    if (!PeekConsoleInputW(hin, recs, to_peek, &got)) {
        return 0;
    }

    for (DWORD i = 0; i < got; i++) {
        if (recs[i].EventType == KEY_EVENT && recs[i].Event.KeyEvent.bKeyDown &&
            recs[i].Event.KeyEvent.uChar.UnicodeChar != 0) {
            return 1;
        }
    }
    return 0;
}

int __cdecl ucrt_conio_common_vcwprintf(uint64_t options, const wchar_t *fmt, UCRT_LOCALE_T *loc,
                                        va_list ap)
{
    if (!fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    wchar_t stack_buf[512];
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int n = ucrt_stdio_common_vswprintf(options | U_PF_STANDARD_SNPRINTF, stack_buf, 512, fmt, loc,
                                        ap_copy);
    va_end(ap_copy);

    if (n < 0) {
        return -1;
    }

    if (n < 512) {
        if (n > 0 && con_write_wstr(stack_buf, (size_t)n) != 0) {
            return -1;
        }

        return n;
    }

    wchar_t *dyn = (wchar_t *)ucrt_malloc(((size_t)n + 1) * sizeof(wchar_t));
    if (!dyn) {
        *ucrt_errno_ptr() = U_ENOMEM;
        return -1;
    }

    int n2 = ucrt_stdio_common_vswprintf(options | U_PF_STANDARD_SNPRINTF, dyn, (size_t)n + 1, fmt,
                                         loc, ap);
    int rc = n2;

    if (n2 > 0 && con_write_wstr(dyn, (size_t)n2) != 0) {
        rc = -1;
    }

    ucrt_free(dyn);
    return rc;
}

/* ucrt_stdio.c -- Buffered FILE* streams and complete UCRT
 * __stdio_common_* printf & scanf engines for PetraOS ucrtbase.dll.
 *
 * Shares g_ucrt_iob[UCRT_MAX_FILES] directly with msvcrt.dll without translation.
 */
#include "ucrt_int.h"

extern void ucrt_io_set_append(int fd);
extern int ucrt_io_get_textmode(int fd);
extern int ucrt_io_last_read_stripped_cr(int fd);

/* ============================================================================
 * SECTION 1: Global Stream Table, Locking, and Initialization
 * ========================================================================== */

UCRT_FILE g_ucrt_iob[UCRT_MAX_FILES];
static UCRT_FILE_EXT g_ucrt_ext[UCRT_MAX_FILES];
static unsigned char g_cr_stripped[UCRT_MAX_FILES];

static SRWLOCK g_stdio_lock = SRWLOCK_INIT;
static volatile LONG g_stdio_inited = 0;
static int g_max_stdio = UCRT_MAX_FILES;
static volatile LONG g_tmp_seq = 0;
static char g_tmpnam_buf[UCRT_PATH_MAX];

static int file_slot(const UCRT_FILE *f)
{
    ptrdiff_t idx;

    if (!f) {
        return -1;
    }

    idx = f - g_ucrt_iob;
    if (idx < 0 || idx >= UCRT_MAX_FILES) {
        return -1;
    }

    if (&g_ucrt_iob[idx] != f) {
        return -1;
    }

    return (int)idx;
}

static UCRT_FILE_EXT *file_ext(const UCRT_FILE *f)
{
    int idx = file_slot(f);
    if (idx < 0) {
        return NULL;
    }

    if (idx < 3 && !g_stdio_inited) {
        ucrt_stdio_init();
    }

    return &g_ucrt_ext[idx];
}

static void ensure_slot_lock(UCRT_FILE_EXT *ext)
{
    if (!ext->lock_init) {
        InitializeCriticalSection(&ext->lock);
        ext->lock_init = 1;
    }
}

void ucrt_stdio_init(void)
{
    if (InterlockedCompareExchange(&g_stdio_inited, 0, 0) != 0) {
        return;
    }

    ucrt_io_init();

    AcquireSRWLockExclusive(&g_stdio_lock);

    if (!g_stdio_inited) {
        int i;
        for (i = 0; i < UCRT_MAX_FILES; i++) {
            g_ucrt_iob[i]._ptr = NULL;
            g_ucrt_iob[i]._cnt = 0;
            g_ucrt_iob[i]._base = NULL;
            g_ucrt_iob[i]._flag = 0;
            g_ucrt_iob[i]._file = -1;
            g_ucrt_iob[i]._charbuf = 0;
            g_ucrt_iob[i]._bufsiz = 0;
            g_ucrt_iob[i]._tmpfname = NULL;
            g_ucrt_ext[i].in_use = 0;
            g_ucrt_ext[i].buf_mode = U_IOFBF;
            g_ucrt_ext[i].dirty_write = 0;
            g_ucrt_ext[i].unget_ch = -1;
            g_ucrt_ext[i].unget_wch = -1;
            g_ucrt_ext[i].proc_handle = NULL;
            g_cr_stripped[i] = 0;
        }

        /* Slot 0: stdin */
        ensure_slot_lock(&g_ucrt_ext[STDIN_FILENO]);
        g_ucrt_iob[STDIN_FILENO]._file = STDIN_FILENO;
        g_ucrt_iob[STDIN_FILENO]._flag = U_IOREAD;
        g_ucrt_ext[STDIN_FILENO].in_use = 1;
        g_ucrt_ext[STDIN_FILENO].buf_mode = U_IOFBF;

        /* Slot 1: stdout */
        ensure_slot_lock(&g_ucrt_ext[STDOUT_FILENO]);
        g_ucrt_iob[STDOUT_FILENO]._file = STDOUT_FILENO;
        g_ucrt_iob[STDOUT_FILENO]._flag = U_IOWRT;
        g_ucrt_ext[STDOUT_FILENO].in_use = 1;
        g_ucrt_ext[STDOUT_FILENO].buf_mode = ucrt_isatty(STDOUT_FILENO) ? U_IOLBF : U_IOFBF;

        /* Slot 2: stderr (unbuffered) */
        ensure_slot_lock(&g_ucrt_ext[STDERR_FILENO]);
        g_ucrt_iob[STDERR_FILENO]._file = STDERR_FILENO;
        g_ucrt_iob[STDERR_FILENO]._flag = U_IOWRT | U_IONBF_F;
        g_ucrt_ext[STDERR_FILENO].in_use = 1;
        g_ucrt_ext[STDERR_FILENO].buf_mode = U_IONBF;

        InterlockedExchange(&g_stdio_inited, 1);
    }

    ReleaseSRWLockExclusive(&g_stdio_lock);
}

UCRT_FILE *__cdecl ucrt_iob_func(unsigned int idx)
{
    if (!g_stdio_inited) {
        ucrt_stdio_init();
    }

    if (idx < 3u) {
        return &g_ucrt_iob[idx];
    }

    return NULL;
}

UCRT_FILE *__cdecl ucrt_iob_base(void)
{
    if (!g_stdio_inited) {
        ucrt_stdio_init();
    }

    return &g_ucrt_iob[0];
}

void __cdecl ucrt_lock_file(UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext = file_ext(f);
    if (ext && ext->lock_init) {
        EnterCriticalSection(&ext->lock);
    }
}

void __cdecl ucrt_unlock_file(UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext = file_ext(f);
    if (ext && ext->lock_init) {
        LeaveCriticalSection(&ext->lock);
    }
}

void __cdecl ucrt_get_stream_buffer_pointers(UCRT_FILE *f, char ***base, char ***ptr, int **cnt)
{
    if (base) {
        *base = f ? &f->_base : NULL;
    }

    if (ptr) {
        *ptr = f ? &f->_ptr : NULL;
    }

    if (cnt) {
        *cnt = f ? &f->_cnt : NULL;
    }
}

int __cdecl ucrt_fileno(UCRT_FILE *f)
{
    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    return f->_file;
}

int __cdecl ucrt_setmaxstdio(int newmax)
{
    if (newmax < _IOB_ENTRIES || newmax > UCRT_MAX_FILES) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    AcquireSRWLockExclusive(&g_stdio_lock);
    g_max_stdio = newmax;
    ReleaseSRWLockExclusive(&g_stdio_lock);
    return newmax;
}

int __cdecl ucrt_getmaxstdio(void) { return g_max_stdio; }

/* Allocate a free slot >= 3 (caller receives it locked? No, initialized and marked in_use) */
static UCRT_FILE *alloc_stream_slot(void)
{
    int i, limit;

    if (!g_stdio_inited) {
        ucrt_stdio_init();
    }

    AcquireSRWLockExclusive(&g_stdio_lock);

    limit = g_max_stdio;
    if (limit > UCRT_MAX_FILES) {
        limit = UCRT_MAX_FILES;
    }

    for (i = 3; i < limit; i++) {
        if (!g_ucrt_ext[i].in_use) {
            ensure_slot_lock(&g_ucrt_ext[i]);
            g_ucrt_ext[i].in_use = 1;
            g_ucrt_ext[i].buf_mode = U_IOFBF;
            g_ucrt_ext[i].dirty_write = 0;
            g_ucrt_ext[i].unget_ch = -1;
            g_ucrt_ext[i].unget_wch = -1;
            g_ucrt_ext[i].proc_handle = NULL;
            g_cr_stripped[i] = 0;
            g_ucrt_iob[i]._ptr = NULL;
            g_ucrt_iob[i]._cnt = 0;
            g_ucrt_iob[i]._base = NULL;
            g_ucrt_iob[i]._flag = 0;
            g_ucrt_iob[i]._file = -1;
            g_ucrt_iob[i]._charbuf = 0;
            g_ucrt_iob[i]._bufsiz = 0;
            g_ucrt_iob[i]._tmpfname = NULL;
            ReleaseSRWLockExclusive(&g_stdio_lock);
            return &g_ucrt_iob[i];
        }
    }
    ReleaseSRWLockExclusive(&g_stdio_lock);
    *ucrt_errno_ptr() = U_EMFILE;
    return NULL;
}

/* ============================================================================
 * SECTION 2: Buffered Stream Operations
 * ========================================================================== */

static int parse_mode_a(const char *mode, int *oflag_out, int *sflag_out, int *has_bt_out)
{
    const char *p = mode;
    int oflag = 0;
    int sflag = 0;
    int has_bt = 0;
    int has_rw = 0;
    char primary;

    if (!p) {
        return -1;
    }

    while (*p == ' ' || *p == '\t') {
        p++;
    }

    primary = *p++;
    if (primary == 'r') {
        oflag = U_O_RDONLY;
        sflag = U_IOREAD;
    } else if (primary == 'w') {
        oflag = U_O_WRONLY | U_O_CREAT | U_O_TRUNC;
        sflag = U_IOWRT;
    } else if (primary == 'a') {
        oflag = U_O_WRONLY | U_O_CREAT | U_O_APPEND;
        sflag = U_IOWRT;
    } else {
        return -1;
    }

    while (*p) {
        char c = *p++;
        if (c == ' ' || c == '\t') {
            continue;
        }

        if (c == '+') {
            if (has_rw) {
                return -1;
            }

            has_rw = 1;
            oflag = (oflag & ~(U_O_RDONLY | U_O_WRONLY)) | U_O_RDWR;
            sflag = U_IORW;
        } else if (c == 'b') {
            oflag = (oflag & ~(U_O_TEXT | U_O_WTEXT | U_O_U16TEXT | U_O_U8TEXT)) | U_O_BINARY;
            has_bt = 1;
        } else if (c == 't') {
            oflag = (oflag & ~(U_O_BINARY | U_O_WTEXT | U_O_U16TEXT | U_O_U8TEXT)) | U_O_TEXT;
            has_bt = 1;
        } else if (c == 'x') {
            if (primary == 'r') {
                return -1;
            }

            oflag |= U_O_EXCL;
        } else if (c == 'N') {
            oflag |= U_O_NOINHERIT;
        } else if (c == 'D') {
            oflag |= U_O_TEMPORARY;
        } else if (c == 'c' || c == 'n' || c == 'S' || c == 'R' || c == 'T') {
            /* Accepted Windows hints / commit flags */
        } else if (c == ',') {
            while (*p == ' ' || *p == '\t') {
                p++;
            }

            if (ucrt_strnicmp(p, "ccs", 3) == 0) {
                p += 3;
                while (*p == ' ' || *p == '\t') {
                    p++;
                }

                if (*p != '=') {
                    return -1;
                }

                p++;
                while (*p == ' ' || *p == '\t') {
                    p++;
                }

                if (ucrt_strnicmp(p, "UTF-8", 5) == 0) {
                    oflag =
                        (oflag & ~(U_O_BINARY | U_O_TEXT | U_O_WTEXT | U_O_U16TEXT)) | U_O_U8TEXT;
                    p += 5;
                    has_bt = 1;
                } else if (ucrt_strnicmp(p, "UTF-16LE", 8) == 0) {
                    oflag =
                        (oflag & ~(U_O_BINARY | U_O_TEXT | U_O_WTEXT | U_O_U8TEXT)) | U_O_U16TEXT;
                    p += 8;
                    has_bt = 1;
                } else if (ucrt_strnicmp(p, "UNICODE", 7) == 0) {
                    oflag =
                        (oflag & ~(U_O_BINARY | U_O_TEXT | U_O_U8TEXT | U_O_U16TEXT)) | U_O_WTEXT;
                    p += 7;
                    has_bt = 1;
                } else {
                    return -1;
                }
            } else {
                return -1;
            }
        } else {
            return -1;
        }
    }

    if (has_bt_out) {
        *has_bt_out = has_bt;
    }

    if (!has_bt) {
        oflag |= (g_ucrt_fmode == U_O_BINARY) ? U_O_BINARY : U_O_TEXT;
    }

    *oflag_out = oflag;
    *sflag_out = sflag;
    return 0;
}

static int parse_mode_w(const wchar_t *wmode, int *oflag_out, int *sflag_out, int *has_bt_out)
{
    char mbuf[64];
    size_t i = 0;

    if (!wmode) {
        return -1;
    }

    while (wmode[i] && i + 1 < sizeof(mbuf)) {
        if (wmode[i] > 0x7Fu) {
            return -1;
        }

        mbuf[i] = (char)wmode[i];
        i++;
    }

    if (wmode[i]) {
        return -1;
    }

    mbuf[i] = '\0';
    return parse_mode_a(mbuf, oflag_out, sflag_out, has_bt_out);
}

static int ensure_stream_buffer(UCRT_FILE *f, UCRT_FILE_EXT *ext)
{
    char *buf;

    if (ext->buf_mode == U_IONBF || (f->_flag & U_IONBF_F)) {
        return 0;
    }

    if (f->_base) {
        return 1;
    }

    buf = (char *)ucrt_malloc(UCRT_BUFSIZ);
    if (!buf) {
        ext->buf_mode = U_IONBF;
        f->_flag |= U_IONBF_F;
        return 0;
    }

    f->_base = buf;
    f->_ptr = buf;
    f->_cnt = 0;
    f->_bufsiz = UCRT_BUFSIZ;
    f->_flag |= U_IOMYBUF;
    return 1;
}

static int count_newlines(const char *p, size_t n)
{
    int cnt = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        if (p[i] == '\n') {
            cnt++;
        }
    }
    return cnt;
}

static int64_t compute_unread_bytes(UCRT_FILE *f, UCRT_FILE_EXT *ext)
{
    int64_t unread = (int64_t)f->_cnt;
    int slot = file_slot(f);

    if (ext->unget_ch >= 0) {
        unread += 1;
    }

    if (ext->unget_wch >= 0) {
        int tm = ucrt_io_get_textmode(f->_file);
        if (tm == U_O_BINARY || tm == U_O_U16TEXT || tm == U_O_WTEXT) {
            unread += 2;
        } else {
            ucrt_wint_t wc = (ucrt_wint_t)ext->unget_wch;
            if (wc < 0x80u) {
                unread += 1;
            } else if (wc < 0x800u) {
                unread += 2;
            } else {
                unread += 3;
            }
        }
    }

    if (f->_cnt > 0 && f->_ptr && ucrt_fd_is_text(f->_file) && slot >= 0 && g_cr_stripped[slot]) {
        unread += count_newlines(f->_ptr, (size_t)f->_cnt);
    }

    return unread;
}

static int write_all_fd(int fd, const char *data, size_t len, size_t *written_out)
{
    size_t done = 0;
    while (done < len) {
        unsigned int chunk = (len - done > 0x40000000u) ? 0x40000000u : (unsigned int)(len - done);

        int w = ucrt_write(fd, data + done, chunk);
        if (w <= 0) {
            if (written_out) {
                *written_out = done;
            }

            return -1;
        }

        done += (size_t)w;
    }

    if (written_out) {
        *written_out = done;
    }

    return 0;
}

int __cdecl ucrt_fflush_nolock(UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;
    int slot;

    if (!f) {
        return ucrt_fflush(NULL);
    }

    ext = file_ext(f);
    if (!ext || f->_file < 0) {
        return 0;
    }

    slot = file_slot(f);

    if (ext->dirty_write) {
        if (f->_base && f->_ptr > f->_base) {
            size_t n = (size_t)(f->_ptr - f->_base);
            if (write_all_fd(f->_file, f->_base, n, NULL) < 0) {
                f->_flag |= U_IOERR;
                f->_ptr = f->_base;
                f->_cnt = 0;
                ext->dirty_write = 0;
                return UCRT_EOF;
            }
        }

        f->_ptr = f->_base;
        f->_cnt = 0;
        ext->dirty_write = 0;
    } else {
        /* On a seekable read stream, rewind OS fd by unread buffered bytes before discarding */
        int64_t unread = compute_unread_bytes(f, ext);
        if (unread > 0) {
            int saved_errno = *ucrt_errno_ptr();
            ucrt_lseeki64(f->_file, -unread, U_SEEK_CUR);
            *ucrt_errno_ptr() = saved_errno;
        }

        f->_ptr = f->_base;
        f->_cnt = 0;
        ext->unget_ch = -1;
        ext->unget_wch = -1;

        if (slot >= 0) {
            g_cr_stripped[slot] = 0;
        }
    }

    return 0;
}

int __cdecl ucrt_fflush(UCRT_FILE *f)
{
    int rc;

    if (!f) {
        int i, err = 0;

        if (!g_stdio_inited) {
            return 0;
        }

        for (i = 0; i < UCRT_MAX_FILES; i++) {
            if (g_ucrt_ext[i].in_use && g_ucrt_iob[i]._file >= 0) {
                ucrt_lock_file(&g_ucrt_iob[i]);

                if (g_ucrt_ext[i].in_use && g_ucrt_iob[i]._file >= 0 && g_ucrt_ext[i].dirty_write) {
                    if (ucrt_fflush_nolock(&g_ucrt_iob[i]) == UCRT_EOF) {
                        err = 1;
                    }
                }

                ucrt_unlock_file(&g_ucrt_iob[i]);
            }
        }
        return err ? UCRT_EOF : 0;
    }

    ucrt_lock_file(f);
    rc = ucrt_fflush_nolock(f);
    ucrt_unlock_file(f);
    return rc;
}

int __cdecl ucrt_flushall(void)
{
    int i, count = 0;

    if (!g_stdio_inited) {
        return 0;
    }

    for (i = 0; i < UCRT_MAX_FILES; i++) {
        if (g_ucrt_ext[i].in_use && g_ucrt_iob[i]._file >= 0) {
            ucrt_lock_file(&g_ucrt_iob[i]);

            if (g_ucrt_ext[i].in_use && g_ucrt_iob[i]._file >= 0) {
                if (g_ucrt_ext[i].dirty_write) {
                    ucrt_fflush_nolock(&g_ucrt_iob[i]);
                }

                count++;
            }

            ucrt_unlock_file(&g_ucrt_iob[i]);
        }
    }
    return count;
}

static int fclose_body_nolock(UCRT_FILE *f, int release_slot)
{
    UCRT_FILE_EXT *ext;
    int slot;
    int rc = 0;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    slot = file_slot(f);

    ext = file_ext(f);
    if (!ext || !ext->in_use) {
        return UCRT_EOF;
    }

    if (f->_file >= 0) {
        if (ext->dirty_write) {
            if (ucrt_fflush_nolock(f) == UCRT_EOF) {
                rc = UCRT_EOF;
            }
        }

        if (ucrt_close(f->_file) < 0) {
            rc = UCRT_EOF;
        }
    }

    if (ext->proc_handle) {
        CloseHandle(ext->proc_handle);
        ext->proc_handle = NULL;
    }

    if ((f->_flag & U_IOMYBUF) && f->_base) {
        ucrt_free(f->_base);
    }

    if (f->_tmpfname) {
        ucrt_remove(f->_tmpfname);
        ucrt_free(f->_tmpfname);
        f->_tmpfname = NULL;
    }

    f->_ptr = NULL;
    f->_cnt = 0;
    f->_base = NULL;
    f->_flag = 0;
    f->_file = -1;
    f->_charbuf = 0;
    f->_bufsiz = 0;

    ext->dirty_write = 0;
    ext->unget_ch = -1;
    ext->unget_wch = -1;
    ext->buf_mode = U_IOFBF;

    if (slot >= 0) {
        g_cr_stripped[slot] = 0;
    }

    if (release_slot) {
        AcquireSRWLockExclusive(&g_stdio_lock);
        ext->in_use = 0;
        ReleaseSRWLockExclusive(&g_stdio_lock);
    }

    return rc;
}

int __cdecl ucrt_fclose_nolock(UCRT_FILE *f) { return fclose_body_nolock(f, 1); }

int __cdecl ucrt_fclose(UCRT_FILE *f)
{
    int rc;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    ucrt_lock_file(f);
    rc = fclose_body_nolock(f, 1);
    ucrt_unlock_file(f);
    return rc;
}

int __cdecl ucrt_fcloseall(void)
{
    int i, closed = 0;

    if (!g_stdio_inited) {
        return 0;
    }

    for (i = 3; i < UCRT_MAX_FILES; i++) {
        if (g_ucrt_ext[i].in_use) {
            ucrt_lock_file(&g_ucrt_iob[i]);

            if (g_ucrt_ext[i].in_use) {
                if (ucrt_fclose_nolock(&g_ucrt_iob[i]) == 0) {
                    closed++;
                }
            }

            ucrt_unlock_file(&g_ucrt_iob[i]);
        }
    }
    return closed;
}

static UCRT_FILE *attach_fd_to_slot(UCRT_FILE *f, int fd, int sflag)
{
    UCRT_FILE_EXT *ext = file_ext(f);
    int slot = file_slot(f);
    f->_file = fd;
    f->_flag = sflag;
    f->_ptr = NULL;
    f->_cnt = 0;
    f->_base = NULL;
    f->_bufsiz = 0;
    f->_charbuf = 0;
    f->_tmpfname = NULL;
    ext->in_use = 1;
    ext->dirty_write = 0;
    ext->unget_ch = -1;
    ext->unget_wch = -1;
    ext->buf_mode = ucrt_isatty(fd) ? U_IOLBF : U_IOFBF;

    if (slot >= 0) {
        g_cr_stripped[slot] = 0;
    }

    return f;
}

UCRT_FILE *__cdecl ucrt_fsopen(const char *path, const char *mode, int shflag)
{
    int oflag = 0, sflag = 0, fd = -1;
    errno_t err;
    UCRT_FILE *f;

    if (!path || !mode) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    if (parse_mode_a(mode, &oflag, &sflag, NULL) < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    err = ucrt_sopen_s(&fd, path, oflag, shflag, U_S_IREAD | U_S_IWRITE);
    if (err != 0 || fd < 0) {
        return NULL;
    }

    f = alloc_stream_slot();
    if (!f) {
        int saved_err = *ucrt_errno_ptr();
        ucrt_close(fd);
        *ucrt_errno_ptr() = saved_err;
        return NULL;
    }

    return attach_fd_to_slot(f, fd, sflag);
}

UCRT_FILE *__cdecl ucrt_wfsopen(const wchar_t *path, const wchar_t *mode, int shflag)
{
    int oflag = 0, sflag = 0, fd = -1;
    errno_t err;
    UCRT_FILE *f;

    if (!path || !mode) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    if (parse_mode_w(mode, &oflag, &sflag, NULL) < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    err = ucrt_wsopen_s(&fd, path, oflag, shflag, U_S_IREAD | U_S_IWRITE);
    if (err != 0 || fd < 0) {
        return NULL;
    }

    f = alloc_stream_slot();
    if (!f) {
        int saved_err = *ucrt_errno_ptr();
        ucrt_close(fd);
        *ucrt_errno_ptr() = saved_err;
        return NULL;
    }

    return attach_fd_to_slot(f, fd, sflag);
}

UCRT_FILE *__cdecl ucrt_fopen(const char *path, const char *mode)
{
    return ucrt_fsopen(path, mode, U_SH_DENYNO);
}

errno_t __cdecl ucrt_fopen_s(UCRT_FILE **pfile, const char *path, const char *mode)
{
    UCRT_FILE *f;

    if (!pfile) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    *pfile = NULL;

    if (!path || !mode) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    f = ucrt_fsopen(path, mode, U_SH_DENYNO);
    if (!f) {
        int e = *ucrt_errno_ptr();
        return e ? e : U_EIO;
    }

    *pfile = f;
    return 0;
}

UCRT_FILE *__cdecl ucrt_wfopen(const wchar_t *path, const wchar_t *mode)
{
    return ucrt_wfsopen(path, mode, U_SH_DENYNO);
}

errno_t __cdecl ucrt_wfopen_s(UCRT_FILE **pfile, const wchar_t *path, const wchar_t *mode)
{
    UCRT_FILE *f;

    if (!pfile) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    *pfile = NULL;

    if (!path || !mode) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    f = ucrt_wfsopen(path, mode, U_SH_DENYNO);
    if (!f) {
        int e = *ucrt_errno_ptr();
        return e ? e : U_EIO;
    }

    *pfile = f;
    return 0;
}

UCRT_FILE *__cdecl ucrt_freopen(const char *path, const char *mode, UCRT_FILE *f)
{
    int oflag = 0, sflag = 0, fd = -1;
    errno_t err;
    UCRT_FILE_EXT *ext;

    if (!path || !mode || !f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    if (parse_mode_a(mode, &oflag, &sflag, NULL) < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    ext = file_ext(f);
    if (!ext) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    ucrt_lock_file(f);

    if (ext->in_use) {
        fclose_body_nolock(f, 0);
    } else {
        AcquireSRWLockExclusive(&g_stdio_lock);
        ext->in_use = 1;
        ReleaseSRWLockExclusive(&g_stdio_lock);
    }

    err = ucrt_sopen_s(&fd, path, oflag, U_SH_DENYNO, U_S_IREAD | U_S_IWRITE);
    if (err != 0 || fd < 0) {
        AcquireSRWLockExclusive(&g_stdio_lock);
        ext->in_use = 0;
        ReleaseSRWLockExclusive(&g_stdio_lock);
        ucrt_unlock_file(f);
        return NULL;
    }

    attach_fd_to_slot(f, fd, sflag);
    ucrt_unlock_file(f);
    return f;
}

errno_t __cdecl ucrt_freopen_s(UCRT_FILE **pfile, const char *path, const char *mode, UCRT_FILE *f)
{
    UCRT_FILE *r;

    if (!pfile) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    *pfile = NULL;

    r = ucrt_freopen(path, mode, f);
    if (!r) {
        int e = *ucrt_errno_ptr();
        return e ? e : U_EIO;
    }

    *pfile = r;
    return 0;
}

UCRT_FILE *__cdecl ucrt_wfreopen(const wchar_t *path, const wchar_t *mode, UCRT_FILE *f)
{
    int oflag = 0, sflag = 0, fd = -1;
    errno_t err;
    UCRT_FILE_EXT *ext;

    if (!path || !mode || !f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    if (parse_mode_w(mode, &oflag, &sflag, NULL) < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    ext = file_ext(f);
    if (!ext) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    ucrt_lock_file(f);

    if (ext->in_use) {
        fclose_body_nolock(f, 0);
    } else {
        AcquireSRWLockExclusive(&g_stdio_lock);
        ext->in_use = 1;
        ReleaseSRWLockExclusive(&g_stdio_lock);
    }

    err = ucrt_wsopen_s(&fd, path, oflag, U_SH_DENYNO, U_S_IREAD | U_S_IWRITE);
    if (err != 0 || fd < 0) {
        AcquireSRWLockExclusive(&g_stdio_lock);
        ext->in_use = 0;
        ReleaseSRWLockExclusive(&g_stdio_lock);
        ucrt_unlock_file(f);
        return NULL;
    }

    attach_fd_to_slot(f, fd, sflag);
    ucrt_unlock_file(f);
    return f;
}

errno_t __cdecl ucrt_wfreopen_s(UCRT_FILE **pfile, const wchar_t *path, const wchar_t *mode,
                                UCRT_FILE *f)
{
    UCRT_FILE *r;

    if (!pfile) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    *pfile = NULL;

    r = ucrt_wfreopen(path, mode, f);
    if (!r) {
        int e = *ucrt_errno_ptr();
        return e ? e : U_EIO;
    }

    *pfile = r;
    return 0;
}

UCRT_FILE *__cdecl ucrt_fdopen(int fd, const char *mode)
{
    int oflag = 0, sflag = 0, has_bt = 0;
    UCRT_FILE *f;

    if (fd < 0 || ucrt_get_osfhandle(fd) == -1) {
        *ucrt_errno_ptr() = U_EBADF;
        return NULL;
    }

    if (!mode || parse_mode_a(mode, &oflag, &sflag, &has_bt) < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    f = alloc_stream_slot();
    if (!f) {
        return NULL;
    }

    if (has_bt) {
        if (oflag & U_O_BINARY) {
            ucrt_setmode(fd, U_O_BINARY);
        } else if (oflag & U_O_U8TEXT) {
            ucrt_setmode(fd, U_O_U8TEXT);
        } else if (oflag & U_O_U16TEXT) {
            ucrt_setmode(fd, U_O_U16TEXT);
        } else if (oflag & U_O_WTEXT) {
            ucrt_setmode(fd, U_O_WTEXT);
        } else if (oflag & U_O_TEXT) {
            ucrt_setmode(fd, U_O_TEXT);
        }
    }

    if (oflag & U_O_APPEND) {
        ucrt_io_set_append(fd);
    }

    return attach_fd_to_slot(f, fd, sflag);
}

/* ---- Buffered Read / Write / Getc / Putc ---- */

static void flush_stdout_before_stdin_read(UCRT_FILE *f)
{
    if (f == &g_ucrt_iob[0] && g_stdio_inited && g_ucrt_ext[1].in_use &&
        g_ucrt_ext[1].buf_mode == U_IOLBF && g_ucrt_ext[1].dirty_write) {
        UCRT_FILE *out = &g_ucrt_iob[1];
        ucrt_lock_file(out);

        if (g_ucrt_ext[1].in_use && g_ucrt_ext[1].buf_mode == U_IOLBF &&
            g_ucrt_ext[1].dirty_write) {
            ucrt_fflush_nolock(out);
        }

        ucrt_unlock_file(out);
    }
}

int __cdecl ucrt_fgetc_nolock(UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;
    unsigned char ch;
    int r, slot;

    if (!f || f->_file < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    if (!(f->_flag & (U_IOREAD | U_IORW))) {
        f->_flag |= U_IOERR;
        *ucrt_errno_ptr() = U_EBADF;
        return UCRT_EOF;
    }

    ext = file_ext(f);
    if (!ext) {
        return UCRT_EOF;
    }

    slot = file_slot(f);

    if (ext->unget_ch >= 0) {
        int c = ext->unget_ch;
        ext->unget_ch = -1;
        f->_flag &= ~U_IOEOF;
        return c;
    }

    if (ext->dirty_write) {
        if (ucrt_fflush_nolock(f) == UCRT_EOF) {
            return UCRT_EOF;
        }
    }

    if (f->_cnt > 0 && f->_ptr) {
        f->_cnt--;
        return (unsigned char)*f->_ptr++;
    }

    flush_stdout_before_stdin_read(f);

    if (ensure_stream_buffer(f, ext)) {
        r = ucrt_read(f->_file, f->_base, (unsigned int)f->_bufsiz);
        if (r > 0) {
            if (slot >= 0) {
                g_cr_stripped[slot] = (unsigned char)ucrt_io_last_read_stripped_cr(f->_file);
            }

            f->_ptr = f->_base + 1;
            f->_cnt = r - 1;
            return (unsigned char)f->_base[0];
        }

        if (slot >= 0) {
            g_cr_stripped[slot] = 0;
        }

        f->_ptr = f->_base;
        f->_cnt = 0;

        if (r == 0) {
            f->_flag |= U_IOEOF;
        } else {
            f->_flag |= U_IOERR;
        }

        return UCRT_EOF;
    }

    /* Unbuffered 1-byte read */
    r = ucrt_read(f->_file, &ch, 1);
    if (r == 1) {
        return (int)ch;
    }

    if (r == 0) {
        f->_flag |= U_IOEOF;
    } else {
        f->_flag |= U_IOERR;
    }

    return UCRT_EOF;
}

int __cdecl ucrt_fgetc(UCRT_FILE *f)
{
    int c;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    ucrt_lock_file(f);
    c = ucrt_fgetc_nolock(f);
    ucrt_unlock_file(f);
    return c;
}

int __cdecl ucrt_fputc_nolock(int c, UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;
    unsigned char ch = (unsigned char)c;

    if (!f || f->_file < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    if (!(f->_flag & (U_IOWRT | U_IORW))) {
        f->_flag |= U_IOERR;
        *ucrt_errno_ptr() = U_EBADF;
        return UCRT_EOF;
    }

    ext = file_ext(f);
    if (!ext) {
        return UCRT_EOF;
    }

    if (!ext->dirty_write) {
        /* Switch from read/idle to write mode */
        int slot = file_slot(f);
        f->_ptr = f->_base;
        f->_cnt = 0;
        ext->unget_ch = -1;
        ext->unget_wch = -1;

        if (slot >= 0) {
            g_cr_stripped[slot] = 0;
        }
    }

    if (ensure_stream_buffer(f, ext)) {
        if (!ext->dirty_write) {
            f->_ptr = f->_base;
            f->_cnt = f->_bufsiz;
            ext->dirty_write = 1;
        }

        if (f->_cnt <= 0) {
            if (ucrt_fflush_nolock(f) == UCRT_EOF) {
                return UCRT_EOF;
            }

            f->_ptr = f->_base;
            f->_cnt = f->_bufsiz;
            ext->dirty_write = 1;
        }

        *f->_ptr++ = (char)ch;
        f->_cnt--;

        if (f->_cnt == 0 || (ext->buf_mode == U_IOLBF && ch == '\n')) {
            if (ucrt_fflush_nolock(f) == UCRT_EOF) {
                return UCRT_EOF;
            }
        }

        return (int)ch;
    }

    /* Unbuffered */
    if (ucrt_write(f->_file, &ch, 1) != 1) {
        f->_flag |= U_IOERR;
        return UCRT_EOF;
    }

    return (int)ch;
}

int __cdecl ucrt_fputc(int c, UCRT_FILE *f)
{
    int r;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    ucrt_lock_file(f);
    r = ucrt_fputc_nolock(c, f);
    ucrt_unlock_file(f);
    return r;
}

static int ungetc_nolock(int c, UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;

    if (c == UCRT_EOF || !f || f->_file < 0) {
        return UCRT_EOF;
    }

    if (!(f->_flag & (U_IOREAD | U_IORW))) {
        f->_flag |= U_IOERR;
        *ucrt_errno_ptr() = U_EBADF;
        return UCRT_EOF;
    }

    ext = file_ext(f);
    if (!ext) {
        return UCRT_EOF;
    }

    if (ext->dirty_write) {
        if (ucrt_fflush_nolock(f) == UCRT_EOF) {
            return UCRT_EOF;
        }
    }

    if (ext->unget_ch < 0) {
        ext->unget_ch = (unsigned char)c;
        f->_flag &= ~U_IOEOF;
        return (unsigned char)c;
    }

    /* Try pushing into read buffer if space before _ptr */
    if (f->_base && f->_ptr > f->_base) {
        *--f->_ptr = (char)(unsigned char)ext->unget_ch;
        f->_cnt++;
        ext->unget_ch = (unsigned char)c;
        f->_flag &= ~U_IOEOF;
        return (unsigned char)c;
    }

    return UCRT_EOF;
}

int __cdecl ucrt_ungetc(int c, UCRT_FILE *f)
{
    int r;

    if (c == UCRT_EOF || !f) {
        return UCRT_EOF;
    }

    ucrt_lock_file(f);
    r = ungetc_nolock(c, f);
    ucrt_unlock_file(f);
    return r;
}

size_t __cdecl ucrt_fread_nolock(void *ptr, size_t size, size_t count, UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;
    size_t total, done = 0;
    char *dst = (char *)ptr;

    if (size == 0 || count == 0) {
        return 0;
    }

    if (!ptr || !f || f->_file < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return 0;
    }

    if (count > ((size_t)-1) / size) {
        *ucrt_errno_ptr() = U_EINVAL;
        return 0;
    }

    total = size * count;

    if (!(f->_flag & (U_IOREAD | U_IORW))) {
        f->_flag |= U_IOERR;
        *ucrt_errno_ptr() = U_EBADF;
        return 0;
    }

    ext = file_ext(f);
    if (!ext) {
        return 0;
    }

    if (ext->dirty_write) {
        if (ucrt_fflush_nolock(f) == UCRT_EOF) {
            return 0;
        }
    }

    /* Consume pushed-back byte first */
    if (ext->unget_ch >= 0 && done < total) {
        dst[done++] = (char)(unsigned char)ext->unget_ch;
        ext->unget_ch = -1;
        f->_flag &= ~U_IOEOF;
    }

    /* Consume existing read buffer */
    if (f->_cnt > 0 && f->_ptr && done < total) {
        size_t avail = (size_t)f->_cnt;
        size_t take = (total - done < avail) ? (total - done) : avail;
        ucrt_mcopy(dst + done, f->_ptr, take);
        f->_ptr += take;
        f->_cnt -= (int)take;
        done += take;
    }

    if (done < total) {
        flush_stdout_before_stdin_read(f);
    }

    while (done < total) {
        size_t rem = total - done;

        int buffered = ensure_stream_buffer(f, ext);
        if (!buffered || rem >= (size_t)f->_bufsiz) {
            unsigned int chunk = (rem > 0x40000000u) ? 0x40000000u : (unsigned int)rem;

            int r = ucrt_read(f->_file, dst + done, chunk);
            if (r > 0) {
                done += (size_t)r;
            } else {
                if (r == 0) {
                    f->_flag |= U_IOEOF;
                } else {
                    f->_flag |= U_IOERR;
                }

                break;
            }
        } else {
            int slot = file_slot(f);

            int r = ucrt_read(f->_file, f->_base, (unsigned int)f->_bufsiz);
            if (r > 0) {
                size_t take = (rem < (size_t)r) ? rem : (size_t)r;

                if (slot >= 0) {
                    g_cr_stripped[slot] = (unsigned char)ucrt_io_last_read_stripped_cr(f->_file);
                }

                ucrt_mcopy(dst + done, f->_base, take);
                f->_ptr = f->_base + take;
                f->_cnt = r - (int)take;
                done += take;
            } else {
                if (slot >= 0) {
                    g_cr_stripped[slot] = 0;
                }

                f->_ptr = f->_base;
                f->_cnt = 0;

                if (r == 0) {
                    f->_flag |= U_IOEOF;
                } else {
                    f->_flag |= U_IOERR;
                }

                break;
            }
        }
    }

    return done / size;
}

size_t __cdecl ucrt_fread(void *ptr, size_t size, size_t count, UCRT_FILE *f)
{
    size_t r;

    if (size == 0 || count == 0) {
        return 0;
    }

    if (!ptr || !f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return 0;
    }

    ucrt_lock_file(f);
    r = ucrt_fread_nolock(ptr, size, count, f);
    ucrt_unlock_file(f);
    return r;
}

size_t __cdecl ucrt_fwrite_nolock(const void *ptr, size_t size, size_t count, UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;
    size_t total, done = 0;
    const char *src = (const char *)ptr;

    if (size == 0 || count == 0) {
        return 0;
    }

    if (!ptr || !f || f->_file < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return 0;
    }

    if (count > ((size_t)-1) / size) {
        *ucrt_errno_ptr() = U_EINVAL;
        return 0;
    }

    total = size * count;

    if (!(f->_flag & (U_IOWRT | U_IORW))) {
        f->_flag |= U_IOERR;
        *ucrt_errno_ptr() = U_EBADF;
        return 0;
    }

    ext = file_ext(f);
    if (!ext) {
        return 0;
    }

    if (!ext->dirty_write) {
        int slot = file_slot(f);
        f->_ptr = f->_base;
        f->_cnt = 0;
        ext->unget_ch = -1;
        ext->unget_wch = -1;

        if (slot >= 0) {
            g_cr_stripped[slot] = 0;
        }
    }

    if (!ensure_stream_buffer(f, ext)) {
        /* Unbuffered direct write */
        while (done < total) {
            unsigned int chunk =
                (total - done > 0x40000000u) ? 0x40000000u : (unsigned int)(total - done);

            int w = ucrt_write(f->_file, src + done, chunk);
            if (w <= 0) {
                f->_flag |= U_IOERR;
                break;
            }

            done += (size_t)w;
        }
        return done / size;
    }

    if (!ext->dirty_write) {
        f->_ptr = f->_base;
        f->_cnt = f->_bufsiz;
        ext->dirty_write = 1;
    }

    while (done < total) {
        size_t rem = total - done;
        int has_nl = 0;

        /* If buffer empty and large write (and not line-buffered), write directly */
        if (f->_ptr == f->_base && rem >= (size_t)f->_bufsiz && ext->buf_mode != U_IOLBF) {
            size_t direct = rem - (rem % (size_t)f->_bufsiz);

            size_t wrote = 0;
            if (write_all_fd(f->_file, src + done, direct, &wrote) < 0) {
                done += wrote;
                f->_flag |= U_IOERR;
                break;
            }

            done += wrote;
            continue;
        }

        if (f->_cnt <= 0) {
            if (ucrt_fflush_nolock(f) == UCRT_EOF) {
                break;
            }

            f->_ptr = f->_base;
            f->_cnt = f->_bufsiz;
            ext->dirty_write = 1;
        }

        {
            size_t space = (size_t)f->_cnt;
            size_t take = (rem < space) ? rem : space;

            if (ext->buf_mode == U_IOLBF) {
                const char *nl = (const char *)memchr(src + done, '\n', take);
                if (nl) {
                    take = (size_t)(nl - (src + done)) + 1;
                    has_nl = 1;
                }
            }

            ucrt_mcopy(f->_ptr, src + done, take);
            f->_ptr += take;
            f->_cnt -= (int)take;
            done += take;

            if (f->_cnt == 0 || has_nl) {
                if (ucrt_fflush_nolock(f) == UCRT_EOF) {
                    break;
                }

                if (done < total) {
                    f->_ptr = f->_base;
                    f->_cnt = f->_bufsiz;
                    ext->dirty_write = 1;
                }
            }
        }
    }

    return done / size;
}

size_t __cdecl ucrt_fwrite(const void *ptr, size_t size, size_t count, UCRT_FILE *f)
{
    size_t r;

    if (size == 0 || count == 0) {
        return 0;
    }

    if (!ptr || !f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return 0;
    }

    ucrt_lock_file(f);
    r = ucrt_fwrite_nolock(ptr, size, count, f);
    ucrt_unlock_file(f);
    return r;
}

/* ---- Seek / Tell / Position ---- */

static int fseeki64_nolock(UCRT_FILE *f, int64_t offset, int origin)
{
    UCRT_FILE_EXT *ext;
    int64_t pos;
    int slot;

    if (!f || f->_file < 0 ||
        (origin != U_SEEK_SET && origin != U_SEEK_CUR && origin != U_SEEK_END)) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ext = file_ext(f);
    if (!ext) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    slot = file_slot(f);

    /* Always clear EOF flag on seek */
    f->_flag &= ~U_IOEOF;

    if (ext->dirty_write) {
        if (ucrt_fflush_nolock(f) == UCRT_EOF) {
            return -1;
        }
    } else if (origin == U_SEEK_CUR) {
        offset -= compute_unread_bytes(f, ext);
    }

    /* Discard read buffer and unget chars */
    f->_ptr = f->_base;
    f->_cnt = 0;
    ext->dirty_write = 0;
    ext->unget_ch = -1;
    ext->unget_wch = -1;

    if (slot >= 0) {
        g_cr_stripped[slot] = 0;
    }

    pos = ucrt_lseeki64(f->_file, offset, origin);
    return (pos < 0) ? -1 : 0;
}

static int64_t ftelli64_nolock(UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;
    int64_t pos;

    if (!f || f->_file < 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ext = file_ext(f);
    if (!ext) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    pos = ucrt_lseeki64(f->_file, 0, U_SEEK_CUR);
    if (pos < 0) {
        return -1;
    }

    if (ext->dirty_write) {
        if (f->_base && f->_ptr > f->_base) {
            size_t buffered = (size_t)(f->_ptr - f->_base);
            pos += (int64_t)buffered;

            if (ucrt_fd_is_text(f->_file)) {
                pos += count_newlines(f->_base, buffered);
            }
        }
    } else {
        pos -= compute_unread_bytes(f, ext);

        if (pos < 0) {
            pos = 0;
        }
    }

    return pos;
}

int __cdecl ucrt_fseek_nolock(UCRT_FILE *f, long offset, int origin)
{
    return fseeki64_nolock(f, (int64_t)offset, origin);
}

int __cdecl ucrt_fseek(UCRT_FILE *f, long offset, int origin)
{
    int r;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_lock_file(f);
    r = fseeki64_nolock(f, (int64_t)offset, origin);
    ucrt_unlock_file(f);
    return r;
}

int __cdecl ucrt_fseeki64(UCRT_FILE *f, int64_t offset, int origin)
{
    int r;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_lock_file(f);
    r = fseeki64_nolock(f, offset, origin);
    ucrt_unlock_file(f);
    return r;
}

long __cdecl ucrt_ftell_nolock(UCRT_FILE *f)
{
    int64_t pos = ftelli64_nolock(f);
    if (pos < 0 || pos > LONG_MAX) {
        if (pos > LONG_MAX) {
            *ucrt_errno_ptr() = U_ERANGE;
        }

        return -1L;
    }

    return (long)pos;
}

long __cdecl ucrt_ftell(UCRT_FILE *f)
{
    long r;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1L;
    }

    ucrt_lock_file(f);
    r = ucrt_ftell_nolock(f);
    ucrt_unlock_file(f);
    return r;
}

int64_t __cdecl ucrt_ftelli64(UCRT_FILE *f)
{
    int64_t r;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_lock_file(f);
    r = ftelli64_nolock(f);
    ucrt_unlock_file(f);
    return r;
}

int __cdecl ucrt_fgetpos(UCRT_FILE *f, ucrt_fpos_t *pos)
{
    int64_t p;

    if (!f || !pos) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    p = ucrt_ftelli64(f);
    if (p < 0) {
        return -1;
    }

    *pos = p;
    return 0;
}

int __cdecl ucrt_fsetpos(UCRT_FILE *f, const ucrt_fpos_t *pos)
{
    if (!f || !pos) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    return ucrt_fseeki64(f, *pos, U_SEEK_SET);
}

void __cdecl ucrt_rewind(UCRT_FILE *f)
{
    if (!f) {
        return;
    }

    ucrt_lock_file(f);
    fseeki64_nolock(f, 0, U_SEEK_SET);
    f->_flag &= ~(U_IOEOF | U_IOERR);
    ucrt_unlock_file(f);
}

/* ---- Wide Character & Line I/O ---- */

static ucrt_wint_t fgetwc_nolock(UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;
    int c, tm;

    if (!f || f->_file < 0) {
        return UCRT_WEOF;
    }

    if (!(f->_flag & (U_IOREAD | U_IORW))) {
        f->_flag |= U_IOERR;
        *ucrt_errno_ptr() = U_EBADF;
        return UCRT_WEOF;
    }

    ext = file_ext(f);
    if (!ext) {
        return UCRT_WEOF;
    }

    if (ext->unget_wch >= 0) {
        ucrt_wint_t wc = (ucrt_wint_t)ext->unget_wch;
        ext->unget_wch = -1;
        f->_flag &= ~U_IOEOF;
        return wc;
    }

    tm = ucrt_io_get_textmode(f->_file);
    if (tm == U_O_BINARY) {
        unsigned char b[2];

        if (ucrt_fread_nolock(b, 1, 2, f) != 2) {
            return UCRT_WEOF;
        }

        return (ucrt_wint_t)((unsigned int)b[0] | ((unsigned int)b[1] << 8));
    }

    if (tm == U_O_U16TEXT || tm == U_O_WTEXT) {
        unsigned char b[2];
        ucrt_wint_t wc;

        if (ucrt_fread_nolock(b, 1, 2, f) != 2) {
            return UCRT_WEOF;
        }

        wc = (ucrt_wint_t)((unsigned int)b[0] | ((unsigned int)b[1] << 8));
        if (wc == 0x000Du) {
            unsigned char nb[2];

            size_t got = ucrt_fread_nolock(nb, 1, 2, f);
            if (got == 2) {
                ucrt_wint_t wc2 = (ucrt_wint_t)((unsigned int)nb[0] | ((unsigned int)nb[1] << 8));
                if (wc2 == 0x000Au) {
                    return 0x000Au;
                }

                if (ext->unget_ch < 0 && f->_base && f->_ptr >= f->_base + 2) {
                    *--f->_ptr = (char)nb[1];
                    *--f->_ptr = (char)nb[0];
                    f->_cnt += 2;
                } else if (ext->unget_ch < 0 && f->_base && f->_ptr > f->_base) {
                    *--f->_ptr = (char)nb[1];
                    f->_cnt++;
                    ext->unget_ch = (int)nb[0];
                } else {
                    ext->unget_wch = (int)wc2;
                }
            } else if (got == 1) {
                ungetc_nolock((int)nb[0], f);

                if (!(f->_flag & U_IOERR)) {
                    f->_flag &= ~U_IOEOF;
                }
            } else {
                if (!(f->_flag & U_IOERR)) {
                    f->_flag &= ~U_IOEOF;
                }
            }
        }

        return wc;
    }

    c = ucrt_fgetc_nolock(f);
    if (c == UCRT_EOF) {
        return UCRT_WEOF;
    }

    if (c < 0x80) {
        return (ucrt_wint_t)c;
    }

    /* Try UTF-8 decode if valid multi-byte sequence, else direct byte */
    if ((c & 0xE0) == 0xC0) {
        int c2 = ucrt_fgetc_nolock(f);
        if (c2 != UCRT_EOF && (c2 & 0xC0) == 0x80) {
            return (ucrt_wint_t)(((c & 0x1F) << 6) | (c2 & 0x3F));
        }

        if (c2 != UCRT_EOF) {
            ungetc_nolock(c2, f);
        }
    } else if ((c & 0xF0) == 0xE0) {
        int c2 = ucrt_fgetc_nolock(f);
        if (c2 != UCRT_EOF && (c2 & 0xC0) == 0x80) {
            int c3 = ucrt_fgetc_nolock(f);
            if (c3 != UCRT_EOF && (c3 & 0xC0) == 0x80) {
                return (ucrt_wint_t)(((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F));
            }

            if (c3 != UCRT_EOF) {
                ungetc_nolock(c3, f);
            }
        }

        if (c2 != UCRT_EOF) {
            ungetc_nolock(c2, f);
        }
    }

    return (ucrt_wint_t)(unsigned char)c;
}

static ucrt_wint_t fputwc_nolock(wchar_t wc, UCRT_FILE *f)
{
    int tm;

    if (!f || f->_file < 0) {
        return UCRT_WEOF;
    }

    if (!(f->_flag & (U_IOWRT | U_IORW))) {
        f->_flag |= U_IOERR;
        *ucrt_errno_ptr() = U_EBADF;
        return UCRT_WEOF;
    }

    tm = ucrt_io_get_textmode(f->_file);
    if (tm == U_O_BINARY) {
        unsigned char b[2];
        b[0] = (unsigned char)(wc & 0xFFu);
        b[1] = (unsigned char)((wc >> 8) & 0xFFu);

        if (ucrt_fwrite_nolock(b, 1, 2, f) != 2) {
            return UCRT_WEOF;
        }

        return (ucrt_wint_t)wc;
    }

    if (tm == U_O_U16TEXT || tm == U_O_WTEXT) {
        if (wc == L'\n') {
            unsigned char crlf[4];
            UCRT_FILE_EXT *ext = file_ext(f);
            crlf[0] = 0x0Du;
            crlf[1] = 0x00u;
            crlf[2] = 0x0Au;
            crlf[3] = 0x00u;

            if (ucrt_fwrite_nolock(crlf, 1, 4, f) != 4) {
                return UCRT_WEOF;
            }

            if (ext && ext->buf_mode == U_IOLBF && ext->dirty_write) {
                if (ucrt_fflush_nolock(f) == UCRT_EOF) {
                    return UCRT_WEOF;
                }
            }

            return (ucrt_wint_t)wc;
        } else {
            unsigned char b[2];
            b[0] = (unsigned char)(wc & 0xFFu);
            b[1] = (unsigned char)((wc >> 8) & 0xFFu);

            if (ucrt_fwrite_nolock(b, 1, 2, f) != 2) {
                return UCRT_WEOF;
            }

            return (ucrt_wint_t)wc;
        }
    }

    if (wc < 0x80u) {
        if (ucrt_fputc_nolock((int)wc, f) == UCRT_EOF) {
            return UCRT_WEOF;
        }

        return (ucrt_wint_t)wc;
    }

    /* Encode BMP wchar as UTF-8 */
    if (wc < 0x800u) {
        char b[2];
        b[0] = (char)(0xC0u | (wc >> 6));
        b[1] = (char)(0x80u | (wc & 0x3Fu));

        if (ucrt_fwrite_nolock(b, 1, 2, f) != 2) {
            return UCRT_WEOF;
        }

        return (ucrt_wint_t)wc;
    } else {
        char b[3];
        b[0] = (char)(0xE0u | (wc >> 12));
        b[1] = (char)(0x80u | ((wc >> 6) & 0x3Fu));
        b[2] = (char)(0x80u | (wc & 0x3Fu));

        if (ucrt_fwrite_nolock(b, 1, 3, f) != 3) {
            return UCRT_WEOF;
        }

        return (ucrt_wint_t)wc;
    }
}

static ucrt_wint_t ungetwc_nolock(ucrt_wint_t c, UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;

    if (c == UCRT_WEOF || !f || f->_file < 0) {
        return UCRT_WEOF;
    }

    if (!(f->_flag & (U_IOREAD | U_IORW))) {
        f->_flag |= U_IOERR;
        *ucrt_errno_ptr() = U_EBADF;
        return UCRT_WEOF;
    }

    ext = file_ext(f);
    if (!ext) {
        return UCRT_WEOF;
    }

    if (ext->dirty_write) {
        if (ucrt_fflush_nolock(f) == UCRT_EOF) {
            return UCRT_WEOF;
        }
    }

    if (ext->unget_wch >= 0) {
        return UCRT_WEOF;
    }

    ext->unget_wch = (int)c;
    f->_flag &= ~U_IOEOF;
    return c;
}

ucrt_wint_t __cdecl ucrt_fgetwc(UCRT_FILE *f)
{
    ucrt_wint_t r;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_WEOF;
    }

    ucrt_lock_file(f);
    r = fgetwc_nolock(f);
    ucrt_unlock_file(f);
    return r;
}

ucrt_wint_t __cdecl ucrt_fputwc(wchar_t c, UCRT_FILE *f)
{
    ucrt_wint_t r;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_WEOF;
    }

    ucrt_lock_file(f);
    r = fputwc_nolock(c, f);
    ucrt_unlock_file(f);
    return r;
}

ucrt_wint_t __cdecl ucrt_ungetwc(ucrt_wint_t c, UCRT_FILE *f)
{
    ucrt_wint_t r;

    if (c == UCRT_WEOF || !f) {
        return UCRT_WEOF;
    }

    ucrt_lock_file(f);
    r = ungetwc_nolock(c, f);
    ucrt_unlock_file(f);
    return r;
}

char *__cdecl ucrt_fgets(char *buf, int maxcount, UCRT_FILE *f)
{
    int i = 0, had_err;

    if (!buf || maxcount <= 0 || !f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    ucrt_lock_file(f);
    had_err = (f->_flag & U_IOERR);
    f->_flag &= ~U_IOERR;
    while (i < maxcount - 1) {
        int c = ucrt_fgetc_nolock(f);
        if (c == UCRT_EOF) {
            if (i == 0 || (f->_flag & U_IOERR)) {
                f->_flag |= had_err;
                ucrt_unlock_file(f);
                return NULL;
            }

            break;
        }

        buf[i++] = (char)c;

        if (c == '\n') {
            break;
        }
    }
    buf[i] = '\0';
    f->_flag |= had_err;
    ucrt_unlock_file(f);
    return buf;
}

int __cdecl ucrt_fputs(const char *s, UCRT_FILE *f)
{
    size_t len, written;

    if (!s || !f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    len = ucrt_strlen(s);
    if (len == 0) {
        return 0;
    }

    written = ucrt_fwrite(s, 1, len, f);
    return (written == len) ? 0 : UCRT_EOF;
}

wchar_t *__cdecl ucrt_fgetws(wchar_t *buf, int maxcount, UCRT_FILE *f)
{
    int i = 0, had_err;

    if (!buf || maxcount <= 0 || !f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    ucrt_lock_file(f);
    had_err = (f->_flag & U_IOERR);
    f->_flag &= ~U_IOERR;
    while (i < maxcount - 1) {
        ucrt_wint_t c = fgetwc_nolock(f);
        if (c == UCRT_WEOF) {
            if (i == 0 || (f->_flag & U_IOERR)) {
                f->_flag |= had_err;
                ucrt_unlock_file(f);
                return NULL;
            }

            break;
        }

        buf[i++] = (wchar_t)c;

        if (c == L'\n') {
            break;
        }
    }
    buf[i] = L'\0';
    f->_flag |= had_err;
    ucrt_unlock_file(f);
    return buf;
}

static int fputws_write_stage(UCRT_FILE *f, const wchar_t *stage, size_t n)
{
    int tm;

    if (n == 0) {
        return 0;
    }

    tm = ucrt_io_get_textmode(f->_file);
    if (tm == U_O_BINARY) {
        size_t bytes = n * sizeof(wchar_t);
        return (ucrt_fwrite_nolock(stage, 1, bytes, f) == bytes) ? 0 : -1;
    }

    if (tm == U_O_U16TEXT || tm == U_O_WTEXT) {
        wchar_t out[512];
        size_t opos = 0, i;
        for (i = 0; i < n; i++) {
            if (stage[i] == L'\n') {
                out[opos++] = 0x000Du;
                out[opos++] = 0x000Au;
            } else {
                out[opos++] = stage[i];
            }
        }
        return (ucrt_fwrite_nolock(out, 1, opos * sizeof(wchar_t), f) == opos * sizeof(wchar_t))
                   ? 0
                   : -1;
    }

    {
        char out[768];
        size_t opos = 0, i;
        for (i = 0; i < n; i++) {
            wchar_t wc = stage[i];
            if (wc < 0x80u) {
                out[opos++] = (char)wc;
            } else if (wc < 0x800u) {
                out[opos++] = (char)(0xC0u | (wc >> 6));
                out[opos++] = (char)(0x80u | (wc & 0x3Fu));
            } else {
                out[opos++] = (char)(0xE0u | (wc >> 12));
                out[opos++] = (char)(0x80u | ((wc >> 6) & 0x3Fu));
                out[opos++] = (char)(0x80u | (wc & 0x3Fu));
            }
        }
        return (ucrt_fwrite_nolock(out, 1, opos, f) == opos) ? 0 : -1;
    }
}

int __cdecl ucrt_fputws(const wchar_t *s, UCRT_FILE *f)
{
    size_t i;
    UCRT_FILE_EXT *ext;

    if (!s || !f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    ucrt_lock_file(f);

    ext = file_ext(f);
    if (ext && (ext->buf_mode == U_IONBF || (f->_flag & U_IONBF_F))) {
        wchar_t stage[256];
        size_t spos = 0;
        for (i = 0; s[i]; i++) {
            stage[spos++] = s[i];

            if (spos == 256) {
                if (fputws_write_stage(f, stage, spos) != 0) {
                    ucrt_unlock_file(f);
                    return UCRT_EOF;
                }

                spos = 0;
            }
        }

        if (spos > 0 && fputws_write_stage(f, stage, spos) != 0) {
            ucrt_unlock_file(f);
            return UCRT_EOF;
        }

        ucrt_unlock_file(f);
        return 0;
    }

    for (i = 0; s[i]; i++) {
        if (fputwc_nolock(s[i], f) == UCRT_WEOF) {
            ucrt_unlock_file(f);
            return UCRT_EOF;
        }
    }
    ucrt_unlock_file(f);
    return 0;
}

int __cdecl ucrt_puts(const char *s)
{
    UCRT_FILE *out = ucrt_iob_func(1);
    size_t len;

    if (!s) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    len = ucrt_strlen(s);
    ucrt_lock_file(out);

    if (len > 0 && ucrt_fwrite_nolock(s, 1, len, out) != len) {
        ucrt_unlock_file(out);
        return UCRT_EOF;
    }

    if (ucrt_fputc_nolock('\n', out) == UCRT_EOF) {
        ucrt_unlock_file(out);
        return UCRT_EOF;
    }

    ucrt_unlock_file(out);
    return 0;
}

int __cdecl ucrt_putchar(int c) { return ucrt_fputc(c, ucrt_iob_func(1)); }

int __cdecl ucrt_getchar(void) { return ucrt_fgetc(ucrt_iob_func(0)); }

ucrt_wint_t __cdecl ucrt_getwchar(void) { return ucrt_fgetwc(ucrt_iob_func(0)); }

/* ---- Error / Buffering Control ---- */

void __cdecl ucrt_clearerr(UCRT_FILE *f)
{
    if (!f) {
        return;
    }

    ucrt_lock_file(f);
    f->_flag &= ~(U_IOEOF | U_IOERR);
    ucrt_unlock_file(f);
}

int __cdecl ucrt_ferror(UCRT_FILE *f)
{
    if (!f) {
        return 0;
    }

    return (f->_flag & U_IOERR) ? 1 : 0;
}

int __cdecl ucrt_feof(UCRT_FILE *f)
{
    if (!f) {
        return 0;
    }

    return (f->_flag & U_IOEOF) ? 1 : 0;
}

int __cdecl ucrt_setvbuf(UCRT_FILE *f, char *buf, int mode, size_t size)
{
    UCRT_FILE_EXT *ext;
    char *new_base = NULL;
    int new_mybuf = 0;
    int slot;

    if (!f || (mode != U_IOFBF && mode != U_IOLBF && mode != U_IONBF)) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ext = file_ext(f);
    if (!ext) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    slot = file_slot(f);

    if (mode != U_IONBF) {
        if (buf == NULL && size == 0) {
            size = UCRT_BUFSIZ;
        }

        if (size < 2 || size > INT_MAX) {
            *ucrt_errno_ptr() = U_EINVAL;
            return -1;
        }

        if (buf) {
            new_base = buf;
            new_mybuf = 0;
        } else {
            new_base = (char *)ucrt_malloc(size);
            if (!new_base) {
                *ucrt_errno_ptr() = U_ENOMEM;
                return -1;
            }

            new_mybuf = 1;
        }
    }

    ucrt_lock_file(f);
    ucrt_fflush_nolock(f);

    if ((f->_flag & U_IOMYBUF) && f->_base) {
        ucrt_free(f->_base);
        f->_base = NULL;
        f->_flag &= ~U_IOMYBUF;
    }

    if (mode == U_IONBF) {
        f->_flag |= U_IONBF_F;
        f->_base = NULL;
        f->_ptr = NULL;
        f->_cnt = 0;
        f->_bufsiz = 0;
        ext->buf_mode = U_IONBF;
    } else {
        f->_flag &= ~U_IONBF_F;
        f->_base = new_base;

        if (new_mybuf) {
            f->_flag |= U_IOMYBUF;
        } else {
            f->_flag &= ~U_IOMYBUF;
        }

        f->_ptr = f->_base;
        f->_cnt = 0;
        f->_bufsiz = (int)size;
        ext->buf_mode = mode;
    }

    ext->dirty_write = 0;
    ext->unget_ch = -1;
    ext->unget_wch = -1;

    if (slot >= 0) {
        g_cr_stripped[slot] = 0;
    }

    ucrt_unlock_file(f);
    return 0;
}

void __cdecl ucrt_setbuf(UCRT_FILE *f, char *buf)
{
    ucrt_setvbuf(f, buf, buf ? U_IOFBF : U_IONBF, UCRT_BUFSIZ);
}

/* ---- Temporary Files, Popen, Perror ---- */

static void fmt_u32_hex(char *dst, uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    int i;
    for (i = 7; i >= 0; i--) {
        dst[i] = hex[v & 0xFu];
        v >>= 4;
    }
    dst[8] = '\0';
}

char *__cdecl ucrt_tmpnam(char *buf)
{
    char dir[UCRT_PATH_MAX];
    char *out = buf ? buf : g_tmpnam_buf;
    DWORD dlen;
    uint32_t pid = (uint32_t)GetCurrentProcessId();
    uint32_t seq;
    char h1[12], h2[12];
    size_t pos;

    dlen = GetTempPathA((DWORD)(sizeof(dir) - 32), dir);
    if (dlen == 0 || dlen >= sizeof(dir) - 32) {
        dir[0] = '.';
        dir[1] = '\\';
        dir[2] = '\0';
        dlen = 2;
    }

    if (dir[dlen - 1] != '\\' && dir[dlen - 1] != '/') {
        dir[dlen++] = '\\';
        dir[dlen] = '\0';
    }

    seq = (uint32_t)InterlockedIncrement(&g_tmp_seq);
    fmt_u32_hex(h1, pid);
    fmt_u32_hex(h2, seq);

    pos = 0;

    if (dlen + 24 >= UCRT_PATH_MAX) {
        dir[0] = '.';
        dir[1] = '\\';
        dlen = 2;
    }

    ucrt_mcopy(out, dir, dlen);
    pos = dlen;
    out[pos++] = 't';
    out[pos++] = 'm';
    out[pos++] = 'p';
    out[pos++] = '_';
    ucrt_mcopy(out + pos, h1, 8);
    pos += 8;
    out[pos++] = '_';
    ucrt_mcopy(out + pos, h2, 8);
    pos += 8;
    out[pos] = '\0';
    return out;
}

UCRT_FILE *__cdecl ucrt_tmpfile(void)
{
    char path[UCRT_PATH_MAX];
    int tries;
    for (tries = 0; tries < 64; tries++) {
        int fd = -1;
        errno_t err;
        ucrt_tmpnam(path);

        err = ucrt_sopen_s(&fd, path, U_O_RDWR | U_O_CREAT | U_O_EXCL | U_O_BINARY | U_O_TEMPORARY,
                           U_SH_DENYRW, U_S_IREAD | U_S_IWRITE);
        if (err == 0 && fd >= 0) {
            UCRT_FILE *f = alloc_stream_slot();
            if (!f) {
                ucrt_close(fd);
                ucrt_remove(path);
                return NULL;
            }

            attach_fd_to_slot(f, fd, U_IORW);
            f->_tmpfname = ucrt_strdup(path);
            return f;
        }
    }
    return NULL;
}

wchar_t *__cdecl ucrt_wtempnam(const wchar_t *dir, const wchar_t *prefix)
{
    wchar_t base[UCRT_PATH_MAX];
    size_t blen = 0, plen = 0;
    const wchar_t *pfx = (prefix && *prefix) ? prefix : L"tmp";
    int tries;
    DWORD attr;

    base[0] = L'\0';

    if (dir && *dir) {
        attr = GetFileAttributesW(dir);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            blen = ucrt_wcsnlen(dir, UCRT_PATH_MAX - 32);
            ucrt_mcopy(base, dir, blen * sizeof(wchar_t));
            base[blen] = L'\0';
        }
    }

    if (blen == 0) {
        DWORD r = GetTempPathW(UCRT_PATH_MAX - 32, base);
        if (r > 0 && r < UCRT_PATH_MAX - 32) {
            blen = (size_t)r;
        } else {
            base[0] = L'.';
            base[1] = L'\\';
            base[2] = L'\0';
            blen = 2;
        }
    }

    if (blen > 0 && base[blen - 1] != L'\\' && base[blen - 1] != L'/') {
        base[blen++] = L'\\';
        base[blen] = L'\0';
    }

    plen = ucrt_wcsnlen(pfx, 16);

    for (tries = 0; tries < 128; tries++) {
        uint32_t seq = (uint32_t)InterlockedIncrement(&g_tmp_seq);
        uint32_t pid = (uint32_t)GetCurrentProcessId();
        char h1[12], h2[12];
        size_t total = blen + plen + 18 + 1;
        wchar_t *res = (wchar_t *)ucrt_malloc(total * sizeof(wchar_t));
        size_t p = 0;
        int k;

        if (!res) {
            *ucrt_errno_ptr() = U_ENOMEM;
            return NULL;
        }

        fmt_u32_hex(h1, pid);
        fmt_u32_hex(h2, seq);
        ucrt_mcopy(res + p, base, blen * sizeof(wchar_t));
        p += blen;
        ucrt_mcopy(res + p, pfx, plen * sizeof(wchar_t));
        p += plen;
        res[p++] = L'_';
        for (k = 0; k < 8; k++) {
            res[p++] = (wchar_t)(unsigned char)h1[k];
        }
        res[p++] = L'_';
        for (k = 0; k < 8; k++) {
            res[p++] = (wchar_t)(unsigned char)h2[k];
        }
        res[p] = L'\0';

        if (GetFileAttributesW(res) == INVALID_FILE_ATTRIBUTES) {
            return res;
        }

        ucrt_free(res);
    }

    *ucrt_errno_ptr() = U_EEXIST;
    return NULL;
}

UCRT_FILE *__cdecl ucrt_wpopen(const wchar_t *cmd, const wchar_t *mode)
{
    int is_read = 0, is_bin = (g_ucrt_fmode == U_O_BINARY) ? 1 : 0;
    const wchar_t *mp = mode;
    SECURITY_ATTRIBUTES sa;
    HANDLE hRead = NULL, hWrite = NULL, hParent = NULL, hChild = NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t comspec[UCRT_PATH_MAX];
    DWORD clen;
    int has_comspec = 0;
    size_t cmdlen, totlen;
    wchar_t *fullcmd;
    int fd, oflag;
    UCRT_FILE *f;

    if (!cmd || !mode) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    while (*mp == L' ' || *mp == L'\t') {
        mp++;
    }

    if (*mp == L'r') {
        is_read = 1;
    } else if (*mp == L'w') {
        is_read = 0;
    } else {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    mp++;
    while (*mp) {
        if (*mp == L'b') {
            is_bin = 1;
        } else if (*mp == L't') {
            is_bin = 0;
        }

        mp++;
    }

    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;

    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        ucrt_set_errno_from_win32(GetLastError());
        return NULL;
    }

    if (is_read) {
        hParent = hRead;
        hChild = hWrite;
    } else {
        hParent = hWrite;
        hChild = hRead;
    }

    SetHandleInformation(hParent, HANDLE_FLAG_INHERIT, 0);

    clen = GetEnvironmentVariableW(L"COMSPEC", comspec, UCRT_PATH_MAX - 1);
    if (clen == 0 || clen >= UCRT_PATH_MAX - 1) {
        ucrt_wcscpy(comspec, L"cmd.exe");
        clen = 7;
        has_comspec = 0;
    } else {
        has_comspec = 1;

        if (clen >= 2 && comspec[0] == L'"' && comspec[clen - 1] == L'"') {
            clen -= 2;
            memmove(comspec, comspec + 1, (size_t)clen * sizeof(wchar_t));
            comspec[clen] = L'\0';
        }
    }

    cmdlen = ucrt_wcslen(cmd);
    totlen = (size_t)clen + 6 + cmdlen + 1;

    fullcmd = (wchar_t *)ucrt_malloc(totlen * sizeof(wchar_t));
    if (!fullcmd) {
        CloseHandle(hRead);
        CloseHandle(hWrite);
        *ucrt_errno_ptr() = U_ENOMEM;
        return NULL;
    }

    fullcmd[0] = L'"';
    ucrt_mcopy(fullcmd + 1, comspec, (size_t)clen * sizeof(wchar_t));
    fullcmd[1 + clen] = L'"';
    fullcmd[2 + clen] = L' ';
    fullcmd[3 + clen] = L'/';
    fullcmd[4 + clen] = L'c';
    fullcmd[5 + clen] = L' ';
    ucrt_mcopy(fullcmd + 6 + clen, cmd, (cmdlen + 1) * sizeof(wchar_t));

    ucrt_mzero(&si, sizeof(si));
    ucrt_mzero(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = is_read ? GetStdHandle(STD_INPUT_HANDLE) : hChild;
    si.hStdOutput = is_read ? hChild : GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    if (!CreateProcessW(comspec, fullcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi) &&
        (has_comspec ||
         !CreateProcessW(NULL, fullcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))) {
        DWORD err = GetLastError();
        ucrt_free(fullcmd);
        CloseHandle(hRead);
        CloseHandle(hWrite);
        ucrt_set_errno_from_win32(err);
        return NULL;
    }

    ucrt_free(fullcmd);
    CloseHandle(hChild);
    CloseHandle(pi.hThread);

    oflag = (is_read ? U_O_RDONLY : U_O_WRONLY) | (is_bin ? U_O_BINARY : U_O_TEXT);

    fd = ucrt_open_osfhandle((intptr_t)hParent, oflag);
    if (fd < 0) {
        CloseHandle(hParent);
        CloseHandle(pi.hProcess);
        return NULL;
    }

    f = ucrt_fdopen(fd, is_read ? (is_bin ? "rb" : "rt") : (is_bin ? "wb" : "wt"));
    if (!f) {
        ucrt_close(fd);
        CloseHandle(pi.hProcess);
        return NULL;
    }

    file_ext(f)->proc_handle = pi.hProcess;
    return f;
}

UCRT_FILE *__cdecl ucrt_popen(const char *cmd, const char *mode)
{
    wchar_t *wcmd, *wmode;
    UCRT_FILE *f;

    if (!cmd || !mode) {
        *ucrt_errno_ptr() = U_EINVAL;
        return NULL;
    }

    wcmd = ucrt_a2w_alloc(cmd);

    wmode = ucrt_a2w_alloc(mode);
    if (!wcmd || !wmode) {
        if (wcmd) {
            ucrt_free(wcmd);
        }

        if (wmode) {
            ucrt_free(wmode);
        }

        *ucrt_errno_ptr() = U_ENOMEM;
        return NULL;
    }

    f = ucrt_wpopen(wcmd, wmode);
    ucrt_free(wcmd);
    ucrt_free(wmode);
    return f;
}

int __cdecl ucrt_pclose(UCRT_FILE *f)
{
    UCRT_FILE_EXT *ext;
    HANDLE hProc = NULL;
    DWORD exit_code = 0;

    if (!f) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ext = file_ext(f);
    if (!ext) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_lock_file(f);
    hProc = ext->proc_handle;
    ext->proc_handle = NULL;
    ucrt_fclose_nolock(f);
    ucrt_unlock_file(f);

    if (!hProc) {
        return -1;
    }

    WaitForSingleObject(hProc, INFINITE);
    GetExitCodeProcess(hProc, &exit_code);
    CloseHandle(hProc);
    return (int)exit_code;
}

void __cdecl ucrt_perror(const char *msg)
{
    int err = *ucrt_errno_ptr();
    const char *estr = ucrt_strerror(err);
    UCRT_FILE *se = ucrt_iob_func(STDERR_FILENO);

    if (!estr) {
        estr = "Unknown error";
    }

    ucrt_lock_file(se);

    if (msg && *msg) {
        ucrt_fwrite_nolock(msg, 1, ucrt_strlen(msg), se);
        ucrt_fwrite_nolock(": ", 1, 2, se);
    }

    ucrt_fwrite_nolock(estr, 1, ucrt_strlen(estr), se);
    ucrt_fputc_nolock('\n', se);
    ucrt_unlock_file(se);
}

void __cdecl ucrt_wperror(const wchar_t *msg)
{
    int err = *ucrt_errno_ptr();
    const char *estr = ucrt_strerror(err);
    UCRT_FILE *se = ucrt_iob_func(STDERR_FILENO);

    if (!estr) {
        estr = "Unknown error";
    }

    ucrt_lock_file(se);

    if (msg && *msg) {
        size_t i;
        for (i = 0; msg[i]; i++) {
            fputwc_nolock(msg[i], se);
        }
        ucrt_fwrite_nolock(": ", 1, 2, se);
    }

    ucrt_fwrite_nolock(estr, 1, ucrt_strlen(estr), se);
    ucrt_fputc_nolock('\n', se);
    ucrt_unlock_file(se);
}

/* ============================================================================
 * SECTION 3: UCRT __stdio_common_* Printf Engine & Exact IEEE-754 Formatter
 * ========================================================================== */

#define PF_FLAG_LEFT  0x01
#define PF_FLAG_PLUS  0x02
#define PF_FLAG_SPACE 0x04
#define PF_FLAG_ALT   0x08
#define PF_FLAG_ZERO  0x10

#define PF_LEN_NONE 0
#define PF_LEN_HH   1
#define PF_LEN_H    2
#define PF_LEN_L    3
#define PF_LEN_LL   4
#define PF_LEN_W    5
#define PF_LEN_LD   6

/* Output sink supporting narrow/wide FILE* and narrow/wide buffers */
typedef struct _PF_SINK {
    int is_wide;
    int is_file;
    UCRT_FILE *file;
    char *nbuf;
    wchar_t *wbuf;
    size_t cap;     /* max chars to store into buffer (excluding NUL) */
    size_t written; /* total logical chars formatted */
    int io_err;
    char *stage_n;    /* local staging buffer for unbuffered narrow FILE* */
    wchar_t *stage_w; /* local staging buffer for unbuffered wide FILE* */
    size_t stage_pos;
    size_t stage_cap;
} PF_SINK;

static void pf_flush_stage(PF_SINK *s)
{
    if (!s->is_file || s->stage_pos == 0) {
        return;
    }

    if (s->stage_n) {
        if (!s->io_err) {
            if (ucrt_fwrite_nolock(s->stage_n, 1, s->stage_pos, s->file) != s->stage_pos) {
                s->io_err = 1;
            }
        }

        s->stage_pos = 0;
        return;
    }

    if (s->stage_w) {
        if (!s->io_err) {
            int tm = ucrt_io_get_textmode(s->file->_file);
            if (tm == U_O_BINARY) {
                size_t bytes = s->stage_pos * sizeof(wchar_t);
                if (ucrt_fwrite_nolock(s->stage_w, 1, bytes, s->file) != bytes) {
                    s->io_err = 1;
                }
            } else if (tm == U_O_U16TEXT || tm == U_O_WTEXT) {
                wchar_t out[512];
                size_t opos = 0, i;
                for (i = 0; i < s->stage_pos; i++) {
                    if (s->stage_w[i] == L'\n') {
                        out[opos++] = 0x000Du;
                        out[opos++] = 0x000Au;
                    } else {
                        out[opos++] = s->stage_w[i];
                    }
                }

                if (ucrt_fwrite_nolock(out, 1, opos * sizeof(wchar_t), s->file) !=
                    opos * sizeof(wchar_t)) {
                    s->io_err = 1;
                }
            } else {
                char out[768];
                size_t opos = 0, i;
                for (i = 0; i < s->stage_pos; i++) {
                    wchar_t wc = s->stage_w[i];
                    if (wc < 0x80u) {
                        out[opos++] = (char)wc;
                    } else if (wc < 0x800u) {
                        out[opos++] = (char)(0xC0u | (wc >> 6));
                        out[opos++] = (char)(0x80u | (wc & 0x3Fu));
                    } else {
                        out[opos++] = (char)(0xE0u | (wc >> 12));
                        out[opos++] = (char)(0x80u | ((wc >> 6) & 0x3Fu));
                        out[opos++] = (char)(0x80u | (wc & 0x3Fu));
                    }
                }

                if (ucrt_fwrite_nolock(out, 1, opos, s->file) != opos) {
                    s->io_err = 1;
                }
            }
        }

        s->stage_pos = 0;
    }
}

static void pf_emit_ascii(PF_SINK *s, char c)
{
    if (s->is_file) {
        if (!s->io_err) {
            if (s->is_wide) {
                if (s->stage_w) {
                    s->stage_w[s->stage_pos++] = (wchar_t)(unsigned char)c;

                    if (s->stage_pos >= s->stage_cap) {
                        pf_flush_stage(s);
                    }
                } else if (fputwc_nolock((wchar_t)(unsigned char)c, s->file) == UCRT_WEOF) {
                    s->io_err = 1;
                }
            } else {
                if (s->stage_n) {
                    s->stage_n[s->stage_pos++] = c;

                    if (s->stage_pos >= s->stage_cap) {
                        pf_flush_stage(s);
                    }
                } else if (ucrt_fputc_nolock((unsigned char)c, s->file) == UCRT_EOF) {
                    s->io_err = 1;
                }
            }
        }
    } else if (s->written < s->cap) {
        if (s->is_wide) {
            if (s->wbuf) {
                s->wbuf[s->written] = (wchar_t)(unsigned char)c;
            }
        } else {
            if (s->nbuf) {
                s->nbuf[s->written] = c;
            }
        }
    }

    s->written++;
}

static void pf_emit_wchar(PF_SINK *s, wchar_t wc)
{
    if (s->is_wide) {
        if (s->is_file) {
            if (!s->io_err) {
                if (s->stage_w) {
                    s->stage_w[s->stage_pos++] = wc;

                    if (s->stage_pos >= s->stage_cap) {
                        pf_flush_stage(s);
                    }
                } else if (fputwc_nolock(wc, s->file) == UCRT_WEOF) {
                    s->io_err = 1;
                }
            }
        } else if (s->written < s->cap && s->wbuf) {
            s->wbuf[s->written] = wc;
        }

        s->written++;
    } else {
        /* Narrow output receiving a wide char */
        if (wc < 0x80u) {
            pf_emit_ascii(s, (char)wc);
        } else {
            char mb[4];
            int n = WideCharToMultiByte(CP_ACP, 0, &wc, 1, mb, (int)sizeof(mb), NULL, NULL);
            int i;

            if (n <= 0) {
                mb[0] = (wc < 0x100u) ? (char)wc : '?';
                n = 1;
            }

            for (i = 0; i < n; i++) {
                pf_emit_ascii(s, mb[i]);
            }
        }
    }
}

static void pf_emit_repeat(PF_SINK *s, char c, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) {
        pf_emit_ascii(s, c);
    }
}

static void pf_emit_ascii_str(PF_SINK *s, const char *str, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++) {
        pf_emit_ascii(s, str[i]);
    }
}

/* ---- Exact IEEE-754 Binary64 to Decimal Digits (Base 10^9 Big-Int) ---- */

typedef struct _DEC_FLOAT {
    char digits[880]; /* exact decimal digits, digits[0] != '0' unless is_zero */
    int ndigits;
    int dec_exp; /* exponent of digits[0]: value = digits[0].digits[1..] * 10^dec_exp */
    int is_zero;
} DEC_FLOAT;

/* Multiply base-10^9 big-int limbs[0..nlimbs-1] by mul (mul <= 5^12 or 2^29) */
static void bigint_mul_u32(uint32_t *limbs, int *nlimbs, uint32_t mul)
{
    uint64_t carry = 0;
    int i, n = *nlimbs;
    for (i = 0; i < n; i++) {
        uint64_t prod = (uint64_t)limbs[i] * (uint64_t)mul + carry;
        limbs[i] = (uint32_t)(prod % 1000000000ULL);
        carry = prod / 1000000000ULL;
    }
    while (carry > 0 && n < 96) {
        limbs[n++] = (uint32_t)(carry % 1000000000ULL);
        carry /= 1000000000ULL;
    }
    *nlimbs = n;
}

static void double_to_exact_decimal(uint64_t mant, int bin_exp, DEC_FLOAT *out)
{
    uint32_t limbs[96];
    int nlimbs = 0;
    int i, pos = 0;
    int exp10_adj = 0;

    if (mant == 0) {
        out->digits[0] = '0';
        out->ndigits = 1;
        out->dec_exp = 0;
        out->is_zero = 1;
        return;
    }

    /* Strip trailing zero bits to minimize work */
    while ((mant & 1ULL) == 0) {
        mant >>= 1;
        bin_exp++;
    }

    /* Initialize big-int from 53-bit mantissa */
    while (mant > 0) {
        limbs[nlimbs++] = (uint32_t)(mant % 1000000000ULL);
        mant /= 1000000000ULL;
    }

    if (bin_exp > 0) {
        /* Multiply by 2^bin_exp in chunks of up to 2^29 */
        int rem = bin_exp;
        while (rem > 0) {
            int step = (rem > 29) ? 29 : rem;
            bigint_mul_u32(limbs, &nlimbs, 1u << step);
            rem -= step;
        }
    } else if (bin_exp < 0) {
        /* mant * 2^(-k) = mant * 5^k * 10^(-k). Multiply by 5^k in chunks of 5^12 */
        int k = -bin_exp;
        int rem = k;
        exp10_adj = -k;
        while (rem > 0) {
            int step = (rem > 12) ? 12 : rem;
            uint32_t p5 = 1;
            int j;
            for (j = 0; j < step; j++) {
                p5 *= 5u;
            }
            bigint_mul_u32(limbs, &nlimbs, p5);
            rem -= step;
        }
    }

    /* Extract decimal digits from most significant limb down to limbs[0] */
    {
        uint32_t top = limbs[nlimbs - 1];
        char tmp[10];
        int t = 0;
        while (top > 0) {
            tmp[t++] = (char)('0' + (top % 10u));
            top /= 10u;
        }
        while (t > 0) {
            out->digits[pos++] = tmp[--t];
        }
    }

    for (i = nlimbs - 2; i >= 0; i--) {
        uint32_t v = limbs[i];
        int d;
        for (d = 8; d >= 0; d--) {
            out->digits[pos + d] = (char)('0' + (v % 10u));
            v /= 10u;
        }
        pos += 9;
    }

    out->dec_exp = (pos - 1) + exp10_adj;
    /* Strip trailing zeros (keep at least 1 digit) */
    while (pos > 1 && out->digits[pos - 1] == '0') {
        pos--;
    }
    out->ndigits = pos;
    out->is_zero = 0;
}

/* Round DEC_FLOAT in-place to `keep` significant digits using exact round-half-to-even. */
static void dec_round(DEC_FLOAT *df, int keep)
{
    int round_up = 0;
    int i;

    if (df->is_zero) {
        return;
    }

    if (keep < 0) {
        df->digits[0] = '0';
        df->ndigits = 1;
        df->dec_exp = 0;
        df->is_zero = 1;
        return;
    }

    if (keep == 0) {
        /* Digit before digits[0] is 0 (even). Round up iff > 0.5 strictly */
        if (df->digits[0] > '5') {
            round_up = 1;
        } else if (df->digits[0] == '5') {
            for (i = 1; i < df->ndigits; i++) {
                if (df->digits[i] != '0') {
                    round_up = 1;
                    break;
                }
            }
        }

        if (round_up) {
            df->digits[0] = '1';
            df->ndigits = 1;
            df->dec_exp += 1;
        } else {
            df->digits[0] = '0';
            df->ndigits = 1;
            df->dec_exp = 0;
            df->is_zero = 1;
        }

        return;
    }

    if (keep >= df->ndigits) {
        return;
    }

    if (df->digits[keep] > '5') {
        round_up = 1;
    } else if (df->digits[keep] == '5') {
        int any_nonzero = 0;
        for (i = keep + 1; i < df->ndigits; i++) {
            if (df->digits[i] != '0') {
                any_nonzero = 1;
                break;
            }
        }

        if (any_nonzero) {
            round_up = 1;
        } else {
            /* Exact tie: round to even */
            round_up = ((df->digits[keep - 1] - '0') & 1) != 0;
        }
    }

    df->ndigits = keep;

    if (round_up) {
        for (i = keep - 1; i >= 0; i--) {
            if (df->digits[i] < '9') {
                df->digits[i]++;
                return;
            }

            df->digits[i] = '0';
        }
        /* Carry overflowed past digits[0] */
        df->digits[0] = '1';
        df->ndigits = 1;
        df->dec_exp += 1;
    }
}

static size_t format_exp_str(char *buf, char exp_ch, int exp_val, int min_digits)
{
    char tmp[16];
    int t = 0, neg = 0, pos = 0;
    unsigned int uexp;

    buf[pos++] = exp_ch;

    if (exp_val < 0) {
        neg = 1;
        uexp = (unsigned int)(-exp_val);
    } else {
        uexp = (unsigned int)exp_val;
    }

    buf[pos++] = neg ? '-' : '+';

    do {
        tmp[t++] = (char)('0' + (uexp % 10u));
        uexp /= 10u;
    } while (uexp > 0);
    while (t < min_digits) {
        tmp[t++] = '0';
    }
    while (t > 0) {
        buf[pos++] = tmp[--t];
    }
    buf[pos] = '\0';
    return (size_t)pos;
}

static void pf_format_float(PF_SINK *s, uint64_t opt, char conv, int flags, int width, int has_prec,
                            int prec, double val)
{
    uint64_t bits;
    int neg, bexp, upper;
    uint64_t frac;
    char sign_ch = 0;

    ucrt_mcopy(&bits, &val, sizeof(bits));
    neg = (int)((bits >> 63) & 1ULL);
    bexp = (int)((bits >> 52) & 0x7FFULL);
    frac = bits & ((1ULL << 52) - 1ULL);
    upper = (conv == 'F' || conv == 'E' || conv == 'G' || conv == 'A');

    if (neg) {
        sign_ch = '-';
    } else if (flags & PF_FLAG_PLUS) {
        sign_ch = '+';
    } else if (flags & PF_FLAG_SPACE) {
        sign_ch = ' ';
    }

    /* Handle Inf and NaN */
    if (bexp == 0x7FF) {
        const char *str;
        size_t slen, sign_len, pad;
        int is_nan = (frac != 0);

        if (opt & U_PF_LEGACY_MSVCRT_COMPAT) {
            if (!is_nan) {
                str = "1.#INF";
            } else if (neg && frac == (1ULL << 51)) {
                str = "1.#IND";
            } else {
                str = "1.#QNAN";
            }
        } else {
            if (!is_nan) {
                str = upper ? "INF" : "inf";
            } else {
                str = upper ? "NAN" : "nan";
            }
        }

        slen = ucrt_strlen(str);
        sign_len = sign_ch ? 1 : 0;
        pad = ((size_t)width > slen + sign_len) ? ((size_t)width - slen - sign_len) : 0;

        if (!(flags & PF_FLAG_LEFT)) {
            pf_emit_repeat(s, ' ', pad);
        }

        if (sign_ch) {
            pf_emit_ascii(s, sign_ch);
        }

        pf_emit_ascii_str(s, str, slen);

        if (flags & PF_FLAG_LEFT) {
            pf_emit_repeat(s, ' ', pad);
        }

        return;
    }

    /* Handle hex float (%a / %A) */
    if (conv == 'a' || conv == 'A') {
        const char *hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
        int lead = 0, exp2 = 0;
        int nibbles[14];
        int n_nib = 0, i, frac_len, has_dot;
        char expbuf[16];
        size_t exp_len, body_len, pfx_len, pad;

        if (bexp == 0 && frac == 0) {
            lead = 0;
            exp2 = 0;
            for (i = 0; i < 13; i++) {
                nibbles[i] = 0;
            }
            n_nib = 0;
        } else {
            if (bexp == 0) {
                lead = 0;
                exp2 = -1022;
            } else {
                lead = 1;
                exp2 = bexp - 1023;
            }

            for (i = 0; i < 13; i++) {
                nibbles[i] = (int)((frac >> (48 - i * 4)) & 0xFULL);
            }
            n_nib = 13;
        }

        if (has_prec) {
            if (prec < 13 && n_nib > prec) {
                /* Round half-to-even at nibble `prec` */
                int rup = 0;

                if (nibbles[prec] > 8) {
                    rup = 1;
                } else if (nibbles[prec] == 8) {
                    int any = 0;
                    for (i = prec + 1; i < 13; i++) {
                        if (nibbles[i] != 0) {
                            any = 1;
                            break;
                        }
                    }

                    if (any) {
                        rup = 1;
                    } else {
                        int prev = (prec > 0) ? nibbles[prec - 1] : lead;
                        rup = (prev & 1);
                    }
                }

                if (rup) {
                    int carry = 1;
                    for (i = prec - 1; i >= 0 && carry; i--) {
                        nibbles[i]++;

                        if (nibbles[i] < 16) {
                            carry = 0;
                        } else {
                            nibbles[i] = 0;
                        }
                    }

                    if (carry) {
                        lead++;

                        if (lead >= 2 && bexp != 0) {
                            lead = 1;
                            exp2++;
                        }
                    }
                }
            }

            frac_len = prec;
        } else {
            while (n_nib > 0 && nibbles[n_nib - 1] == 0) {
                n_nib--;
            }
            frac_len = n_nib;
        }

        has_dot = (frac_len > 0 || (flags & PF_FLAG_ALT));
        exp_len = format_exp_str(expbuf, upper ? 'P' : 'p', exp2, 1);
        pfx_len = (sign_ch ? 1u : 0u) + 2u; /* sign + "0x" */
        body_len = 1u + (has_dot ? 1u : 0u) + (size_t)frac_len + exp_len;
        pad = ((size_t)width > pfx_len + body_len) ? ((size_t)width - pfx_len - body_len) : 0;

        if (!(flags & PF_FLAG_LEFT) && !(flags & PF_FLAG_ZERO)) {
            pf_emit_repeat(s, ' ', pad);
        }

        if (sign_ch) {
            pf_emit_ascii(s, sign_ch);
        }

        pf_emit_ascii(s, '0');
        pf_emit_ascii(s, upper ? 'X' : 'x');

        if (!(flags & PF_FLAG_LEFT) && (flags & PF_FLAG_ZERO)) {
            pf_emit_repeat(s, '0', pad);
        }

        pf_emit_ascii(s, hex[lead]);

        if (has_dot) {
            pf_emit_ascii(s, '.');
        }

        for (i = 0; i < frac_len; i++) {
            int d = (i < 13) ? nibbles[i] : 0;
            pf_emit_ascii(s, hex[d]);
        }
        pf_emit_ascii_str(s, expbuf, exp_len);

        if (flags & PF_FLAG_LEFT) {
            pf_emit_repeat(s, ' ', pad);
        }

        return;
    }

    /* Decimal floating-point (%f/%F, %e/%E, %g/%G) */
    {
        DEC_FLOAT df;
        uint64_t mant;
        int bin_exp;
        int mode; /* 0 = f, 1 = e */
        int frac_digits = 0;
        int has_dot;
        char expbuf[16];
        size_t exp_len = 0, body_len, sign_len, pad;
        int min_exp_digits = (opt & U_PF_LEGACY_THREE_DIGIT_EXPONENT) ? 3 : 2;
        int i;

        if (!has_prec) {
            prec = 6;
        }

        if (bexp == 0) {
            mant = frac;
            bin_exp = -1022 - 52;
        } else {
            mant = (1ULL << 52) | frac;
            bin_exp = (bexp - 1023) - 52;
        }

        double_to_exact_decimal(mant, bin_exp, &df);

        if (conv == 'f' || conv == 'F') {
            mode = 0;

            if (!df.is_zero) {
                int keep = df.dec_exp + 1 + prec;
                dec_round(&df, keep);
            }

            frac_digits = prec;
        } else if (conv == 'e' || conv == 'E') {
            mode = 1;

            if (!df.is_zero) {
                dec_round(&df, prec + 1);
            }

            frac_digits = prec;
        } else {
            /* %g / %G */
            int gprec = (prec == 0) ? 1 : prec;
            int X;

            if (!df.is_zero) {
                dec_round(&df, gprec);

                if (!(flags & PF_FLAG_ALT)) {
                    while (df.ndigits > 1 && df.digits[df.ndigits - 1] == '0') {
                        df.ndigits--;
                    }
                }
            }

            X = df.is_zero ? 0 : df.dec_exp;
            if (X < -4 || X >= gprec) {
                mode = 1;

                if (flags & PF_FLAG_ALT) {
                    frac_digits = gprec - 1;
                } else {
                    frac_digits = (df.ndigits > 1) ? (df.ndigits - 1) : 0;
                }
            } else {
                mode = 0;

                if (flags & PF_FLAG_ALT) {
                    frac_digits = gprec - 1 - X;
                    if (frac_digits < 0) {
                        frac_digits = 0;
                    }
                } else if (df.is_zero) {
                    frac_digits = 0;
                } else {
                    int last_place = X - (df.ndigits - 1);
                    frac_digits = (last_place < 0) ? (-last_place) : 0;
                }
            }
        }

        has_dot = (frac_digits > 0 || (flags & PF_FLAG_ALT));

        if (mode == 1) {
            exp_len = format_exp_str(expbuf, upper ? 'E' : 'e', df.is_zero ? 0 : df.dec_exp,
                                     min_exp_digits);
            body_len = 1u + (has_dot ? 1u : 0u) + (size_t)frac_digits + exp_len;
        } else {
            size_t int_digits = (!df.is_zero && df.dec_exp >= 0) ? (size_t)(df.dec_exp + 1) : 1u;
            body_len = int_digits + (has_dot ? 1u : 0u) + (size_t)frac_digits;
        }

        sign_len = sign_ch ? 1u : 0u;
        pad = ((size_t)width > sign_len + body_len) ? ((size_t)width - sign_len - body_len) : 0;

        if (!(flags & PF_FLAG_LEFT) && !(flags & PF_FLAG_ZERO)) {
            pf_emit_repeat(s, ' ', pad);
        }

        if (sign_ch) {
            pf_emit_ascii(s, sign_ch);
        }

        if (!(flags & PF_FLAG_LEFT) && (flags & PF_FLAG_ZERO)) {
            pf_emit_repeat(s, '0', pad);
        }

        if (mode == 1) {
            pf_emit_ascii(s, df.is_zero ? '0' : df.digits[0]);

            if (has_dot) {
                pf_emit_ascii(s, '.');
            }

            for (i = 1; i <= frac_digits; i++) {
                pf_emit_ascii(s, (!df.is_zero && i < df.ndigits) ? df.digits[i] : '0');
            }
            pf_emit_ascii_str(s, expbuf, exp_len);
        } else {
            if (df.is_zero) {
                pf_emit_ascii(s, '0');

                if (has_dot) {
                    pf_emit_ascii(s, '.');
                }

                pf_emit_repeat(s, '0', (size_t)frac_digits);
            } else if (df.dec_exp >= 0) {
                for (i = 0; i <= df.dec_exp; i++) {
                    pf_emit_ascii(s, (i < df.ndigits) ? df.digits[i] : '0');
                }

                if (has_dot) {
                    pf_emit_ascii(s, '.');
                }

                for (i = 0; i < frac_digits; i++) {
                    int idx = df.dec_exp + 1 + i;
                    pf_emit_ascii(s, (idx < df.ndigits) ? df.digits[idx] : '0');
                }
            } else {
                int lead_zeros = -df.dec_exp - 1;
                pf_emit_ascii(s, '0');

                if (has_dot) {
                    pf_emit_ascii(s, '.');
                }

                for (i = 0; i < frac_digits; i++) {
                    if (i < lead_zeros) {
                        pf_emit_ascii(s, '0');
                    } else {
                        int idx = i - lead_zeros;
                        pf_emit_ascii(s, (idx < df.ndigits) ? df.digits[idx] : '0');
                    }
                }
            }
        }

        if (flags & PF_FLAG_LEFT) {
            pf_emit_repeat(s, ' ', pad);
        }
    }
}

static void pf_format_int(PF_SINK *s, int flags, int width, int has_prec, int prec, uint64_t uval,
                          int is_neg, unsigned int base, int upper, const char *prefix,
                          size_t pfx_len)
{
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[32];
    size_t n = 0, zeros = 0, total, pad;
    char sign_ch = 0;

    if (is_neg) {
        sign_ch = '-';
    } else if (flags & PF_FLAG_PLUS) {
        sign_ch = '+';
    } else if (flags & PF_FLAG_SPACE) {
        sign_ch = ' ';
    }

    if (uval == 0 && has_prec && prec == 0) {
        n = 0;
    } else {
        do {
            tmp[n++] = digs[uval % base];
            uval /= base;
        } while (uval > 0);
    }

    if (has_prec) {
        if ((size_t)prec > n) {
            zeros = (size_t)prec - n;
        }

        flags &= ~PF_FLAG_ZERO; /* precision overrides '0' flag */
    }

    /* Special octal '#' rule: ensure at least one leading '0' */
    if (base == 8 && (flags & PF_FLAG_ALT)) {
        if (zeros == 0 && (n == 0 || tmp[n - 1] != '0')) {
            zeros = 1;
        }
    }

    total = (sign_ch ? 1u : 0u) + pfx_len + zeros + n;
    pad = ((size_t)width > total) ? ((size_t)width - total) : 0;

    if (!(flags & PF_FLAG_LEFT) && !(flags & PF_FLAG_ZERO)) {
        pf_emit_repeat(s, ' ', pad);
    }

    if (sign_ch) {
        pf_emit_ascii(s, sign_ch);
    }

    if (pfx_len > 0) {
        pf_emit_ascii_str(s, prefix, pfx_len);
    }

    if (!(flags & PF_FLAG_LEFT) && (flags & PF_FLAG_ZERO)) {
        pf_emit_repeat(s, '0', pad);
    }

    if (zeros > 0) {
        pf_emit_repeat(s, '0', zeros);
    }

    while (n > 0) {
        pf_emit_ascii(s, tmp[--n]);
    }

    if (flags & PF_FLAG_LEFT) {
        pf_emit_repeat(s, ' ', pad);
    }
}

/* Unified core printf loop (reads either narrow or wide format string) */
static size_t pf_core(PF_SINK *s, uint64_t opt, const char *nfmt, const wchar_t *wfmt, va_list ap)
{
    int is_wide_fmt = (wfmt != NULL);
    size_t idx = 0;

    for (;;) {
        unsigned int ch =
            is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
        if (ch == 0) {
            break;
        }

        idx++;

        if (ch != '%') {
            if (is_wide_fmt) {
                pf_emit_wchar(s, (wchar_t)ch);
            } else {
                pf_emit_ascii(s, (char)ch);
            }

            continue;
        }

        /* Parse format specification */
        {
            int flags = 0;
            int width = 0;
            int has_prec = 0;
            int prec = 0;
            int len_mod = PF_LEN_NONE;
            unsigned int conv;

            /* 1. Flags */
            for (;;) {
                ch = is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
                if (ch == '-') {
                    flags |= PF_FLAG_LEFT;
                } else if (ch == '+') {
                    flags |= PF_FLAG_PLUS;
                } else if (ch == ' ') {
                    flags |= PF_FLAG_SPACE;
                } else if (ch == '#') {
                    flags |= PF_FLAG_ALT;
                } else if (ch == '0') {
                    flags |= PF_FLAG_ZERO;
                } else {
                    break;
                }

                idx++;
            }

            if (flags & PF_FLAG_LEFT) {
                flags &= ~PF_FLAG_ZERO;
            }

            if (flags & PF_FLAG_PLUS) {
                flags &= ~PF_FLAG_SPACE;
            }

            /* 2. Width */
            ch = is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
            if (ch == '*') {
                int w = va_arg(ap, int);
                idx++;

                if (w < 0) {
                    flags |= PF_FLAG_LEFT;
                    flags &= ~PF_FLAG_ZERO;
                    width = (w == INT_MIN) ? INT_MAX : -w;
                } else {
                    width = w;
                }
            } else {
                while (ch >= '0' && ch <= '9') {
                    if (width < 100000000) {
                        width = width * 10 + (int)(ch - '0');
                    }

                    idx++;
                    ch = is_wide_fmt ? (unsigned int)wfmt[idx]
                                     : (unsigned int)(unsigned char)nfmt[idx];
                }
            }

            /* 3. Precision */
            ch = is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
            if (ch == '.') {
                has_prec = 1;
                idx++;

                ch = is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
                if (ch == '*') {
                    int pr = va_arg(ap, int);
                    idx++;

                    if (pr < 0) {
                        has_prec = 0;
                        prec = 0;
                    } else {
                        prec = pr;
                    }
                } else {
                    while (ch >= '0' && ch <= '9') {
                        if (prec < 100000000) {
                            prec = prec * 10 + (int)(ch - '0');
                        }

                        idx++;
                        ch = is_wide_fmt ? (unsigned int)wfmt[idx]
                                         : (unsigned int)(unsigned char)nfmt[idx];
                    }
                }
            }

            /* 4. Length modifier */
            ch = is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
            if (ch == 'h') {
                idx++;

                ch = is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
                if (ch == 'h') {
                    len_mod = PF_LEN_HH;
                    idx++;
                } else {
                    len_mod = PF_LEN_H;
                }
            } else if (ch == 'l') {
                idx++;

                ch = is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
                if (ch == 'l') {
                    len_mod = PF_LEN_LL;
                    idx++;
                } else {
                    len_mod = PF_LEN_L;
                }
            } else if (ch == 'I') {
                unsigned int c1 = is_wide_fmt ? (unsigned int)wfmt[idx + 1]
                                              : (unsigned int)(unsigned char)nfmt[idx + 1];

                unsigned int c2 = c1 ? (is_wide_fmt ? (unsigned int)wfmt[idx + 2]
                                                    : (unsigned int)(unsigned char)nfmt[idx + 2])
                                     : 0;
                if (c1 == '6' && c2 == '4') {
                    len_mod = PF_LEN_LL;
                    idx += 3;
                } else if (c1 == '3' && c2 == '2') {
                    len_mod = PF_LEN_NONE;
                    idx += 3;
                } else {
                    len_mod = PF_LEN_LL; /* x64 pointer-sized */
                    idx += 1;
                }
            } else if (ch == 'j' || ch == 'z' || ch == 't') {
                len_mod = PF_LEN_LL;
                idx++;
            } else if (ch == 'L') {
                len_mod = PF_LEN_LD;
                idx++;
            } else if (ch == 'w') {
                len_mod = PF_LEN_W;
                idx++;
            }

            /* 5. Conversion specifier */
            conv = is_wide_fmt ? (unsigned int)wfmt[idx] : (unsigned int)(unsigned char)nfmt[idx];
            if (conv == 0) {
                break;
            }

            idx++;

            switch (conv) {
            case '%': pf_emit_ascii(s, '%'); break;

            case 'd':
            case 'i': {
                int64_t sval;
                uint64_t uval;
                int neg = 0;

                if (len_mod == PF_LEN_LL) {
                    sval = va_arg(ap, int64_t);
                } else if (len_mod == PF_LEN_L) {
                    sval = (int64_t)va_arg(ap, long);
                } else if (len_mod == PF_LEN_H) {
                    sval = (int64_t)(short)va_arg(ap, int);
                } else if (len_mod == PF_LEN_HH) {
                    sval = (int64_t)(signed char)va_arg(ap, int);
                } else {
                    sval = (int64_t)va_arg(ap, int);
                }

                if (sval < 0) {
                    neg = 1;
                    uval = (uint64_t)(-(sval + 1)) + 1ULL;
                } else {
                    uval = (uint64_t)sval;
                }

                pf_format_int(s, flags, width, has_prec, prec, uval, neg, 10, 0, NULL, 0);
                break;
            }

            case 'u':
            case 'o':
            case 'x':
            case 'X': {
                uint64_t uval;
                unsigned int base = (conv == 'u') ? 10u : (conv == 'o' ? 8u : 16u);
                int upper = (conv == 'X');
                const char *pfx = NULL;
                size_t pfx_len = 0;

                if (len_mod == PF_LEN_LL) {
                    uval = va_arg(ap, uint64_t);
                } else if (len_mod == PF_LEN_L) {
                    uval = (uint64_t)va_arg(ap, unsigned long);
                } else if (len_mod == PF_LEN_H) {
                    uval = (uint64_t)(unsigned short)va_arg(ap, unsigned int);
                } else if (len_mod == PF_LEN_HH) {
                    uval = (uint64_t)(unsigned char)va_arg(ap, unsigned int);
                } else {
                    uval = (uint64_t)va_arg(ap, unsigned int);
                }

                if ((flags & PF_FLAG_ALT) && (conv == 'x' || conv == 'X') && uval != 0) {
                    pfx = upper ? "0X" : "0x";
                    pfx_len = 2;
                }

                flags &= ~(PF_FLAG_PLUS | PF_FLAG_SPACE);
                pf_format_int(s, flags, width, has_prec, prec, uval, 0, base, upper, pfx, pfx_len);
                break;
            }

            case 'p': {
                uintptr_t pval = (uintptr_t)va_arg(ap, void *);
                int pprec = has_prec ? prec : 16;
                flags &= ~(PF_FLAG_PLUS | PF_FLAG_SPACE | PF_FLAG_ALT);
                pf_format_int(s, flags, width, 1, pprec, (uint64_t)pval, 0, 16, 1, NULL, 0);
                break;
            }

            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G':
            case 'a':
            case 'A': {
                double dval = va_arg(ap, double);
                pf_format_float(s, opt, (char)conv, flags, width, has_prec, prec, dval);
                break;
            }

            case 'c':
            case 'C': {
                int is_wide_arg;
                size_t pad;

                if (len_mod == PF_LEN_L || len_mod == PF_LEN_W) {
                    is_wide_arg = 1;
                } else if (len_mod == PF_LEN_H) {
                    is_wide_arg = 0;
                } else if (is_wide_fmt) {
                    int legacy = (opt & U_PF_LEGACY_WIDE_SPECIFIERS) != 0;
                    is_wide_arg = (conv == 'c') ? legacy : !legacy;
                } else {
                    is_wide_arg = (conv == 'C') ? 1 : 0;
                }

                pad = (width > 1) ? (size_t)(width - 1) : 0;

                if (!(flags & PF_FLAG_LEFT)) {
                    pf_emit_repeat(s, (flags & PF_FLAG_ZERO) ? '0' : ' ', pad);
                }

                if (is_wide_arg) {
                    wchar_t wc = (wchar_t)va_arg(ap, int);
                    pf_emit_wchar(s, wc);
                } else {
                    char c = (char)va_arg(ap, int);
                    pf_emit_ascii(s, c);
                }

                if (flags & PF_FLAG_LEFT) {
                    pf_emit_repeat(s, ' ', pad);
                }

                break;
            }

            case 's':
            case 'S': {
                int is_wide_arg;
                size_t pad, i;

                if (len_mod == PF_LEN_L || len_mod == PF_LEN_W) {
                    is_wide_arg = 1;
                } else if (len_mod == PF_LEN_H) {
                    is_wide_arg = 0;
                } else if (is_wide_fmt) {
                    int legacy = (opt & U_PF_LEGACY_WIDE_SPECIFIERS) != 0;
                    is_wide_arg = (conv == 's') ? legacy : !legacy;
                } else {
                    is_wide_arg = (conv == 'S') ? 1 : 0;
                }

                if (is_wide_arg) {
                    const wchar_t *ws = va_arg(ap, const wchar_t *);
                    size_t slen;

                    if (!ws) {
                        ws = L"(null)";
                    }

                    slen = has_prec ? ucrt_wcsnlen(ws, (size_t)prec) : ucrt_wcslen(ws);
                    pad = ((size_t)width > slen) ? ((size_t)width - slen) : 0;

                    if (!(flags & PF_FLAG_LEFT)) {
                        pf_emit_repeat(s, (flags & PF_FLAG_ZERO) ? '0' : ' ', pad);
                    }

                    for (i = 0; i < slen; i++) {
                        pf_emit_wchar(s, ws[i]);
                    }

                    if (flags & PF_FLAG_LEFT) {
                        pf_emit_repeat(s, ' ', pad);
                    }
                } else {
                    const char *ns = va_arg(ap, const char *);
                    size_t slen;

                    if (!ns) {
                        ns = "(null)";
                    }

                    slen = has_prec ? ucrt_strnlen(ns, (size_t)prec) : ucrt_strlen(ns);
                    pad = ((size_t)width > slen) ? ((size_t)width - slen) : 0;

                    if (!(flags & PF_FLAG_LEFT)) {
                        pf_emit_repeat(s, (flags & PF_FLAG_ZERO) ? '0' : ' ', pad);
                    }

                    for (i = 0; i < slen; i++) {
                        pf_emit_ascii(s, ns[i]);
                    }

                    if (flags & PF_FLAG_LEFT) {
                        pf_emit_repeat(s, ' ', pad);
                    }
                }

                break;
            }

            case 'n':
                /* Safe no-op: pop pointer so subsequent va_list arguments stay aligned */
                (void)va_arg(ap, void *);
                break;

            default:
                /* Unknown specifier: emit literally */
                if (is_wide_fmt) {
                    pf_emit_wchar(s, (wchar_t)conv);
                } else {
                    pf_emit_ascii(s, (char)conv);
                }

                break;
            }
        }
    }

    return s->written;
}

/* ---- Exported __stdio_common_* Printf Functions ---- */

int __cdecl ucrt_stdio_common_vfprintf(uint64_t opt, UCRT_FILE *f, const char *fmt, void *loc,
                                       va_list ap)
{
    PF_SINK s;
    UCRT_FILE_EXT *ext;
    char stage[512];
    size_t total;
    (void)loc;

    if (!f || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_mzero(&s, sizeof(s));
    s.is_wide = 0;
    s.is_file = 1;
    s.file = f;

    ucrt_lock_file(f);

    ext = file_ext(f);
    if (ext && (ext->buf_mode == U_IONBF || (f->_flag & U_IONBF_F))) {
        s.stage_n = stage;
        s.stage_cap = sizeof(stage);
    }

    total = pf_core(&s, opt, fmt, NULL, ap);
    pf_flush_stage(&s);
    ucrt_unlock_file(f);

    if (s.io_err) {
        return -1;
    }

    return (int)total;
}

int __cdecl ucrt_stdio_common_vfwprintf(uint64_t opt, UCRT_FILE *f, const wchar_t *fmt, void *loc,
                                        va_list ap)
{
    PF_SINK s;
    UCRT_FILE_EXT *ext;
    wchar_t stage[256];
    size_t total;
    (void)loc;

    if (!f || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_mzero(&s, sizeof(s));
    s.is_wide = 1;
    s.is_file = 1;
    s.file = f;

    ucrt_lock_file(f);

    ext = file_ext(f);
    if (ext && (ext->buf_mode == U_IONBF || (f->_flag & U_IONBF_F))) {
        s.stage_w = stage;
        s.stage_cap = sizeof(stage) / sizeof(stage[0]);
    }

    total = pf_core(&s, opt, NULL, fmt, ap);
    pf_flush_stage(&s);
    ucrt_unlock_file(f);

    if (s.io_err) {
        return -1;
    }

    return (int)total;
}

int __cdecl ucrt_stdio_common_vsprintf(uint64_t opt, char *buf, size_t cnt, const char *fmt,
                                       void *loc, va_list ap)
{
    PF_SINK s;
    size_t total;
    (void)loc;

    if (!fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (!buf) {
        if (cnt == 0) {
            ucrt_mzero(&s, sizeof(s));
            total = pf_core(&s, opt, fmt, NULL, ap);
            return (int)total;
        }

        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_mzero(&s, sizeof(s));
    s.is_wide = 0;
    s.is_file = 0;
    s.nbuf = buf;

    if (opt & U_PF_STANDARD_SNPRINTF) {
        s.cap = (cnt > 0) ? (cnt - 1) : 0;
        total = pf_core(&s, opt, fmt, NULL, ap);

        if (cnt > 0) {
            buf[(total < cnt) ? total : (cnt - 1)] = '\0';
        }

        return (int)total;
    }

    if (opt & U_PF_LEGACY_VSPRINTF_NULL_TERM) {
        s.cap = cnt;

        total = pf_core(&s, opt, fmt, NULL, ap);
        if (total < cnt) {
            buf[total] = '\0';
            return (int)total;
        }

        if (total == cnt) {
            /* Buffer exactly full: do not NUL-terminate */
            return (int)total;
        }

        /* Truncated: do not NUL-terminate, return -1 */
        return -1;
    }

    /* Neither 0x01 nor 0x02 */
    if (cnt == 0) {
        return -2;
    }

    s.cap = cnt - 1;

    total = pf_core(&s, opt, fmt, NULL, ap);
    if (total < cnt) {
        buf[total] = '\0';
        return (int)total;
    }

    buf[cnt - 1] = '\0';
    return -2;
}

int __cdecl ucrt_stdio_common_vsprintf_s(uint64_t opt, char *buf, size_t cnt, const char *fmt,
                                         void *loc, va_list ap)
{
    PF_SINK s;
    size_t total;
    (void)loc;

    if (!buf || cnt == 0 || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_mzero(&s, sizeof(s));
    s.nbuf = buf;
    s.cap = cnt - 1;

    total = pf_core(&s, opt, fmt, NULL, ap);
    if (total >= cnt) {
        buf[0] = '\0';
        *ucrt_errno_ptr() = U_ERANGE;
        return -1;
    }

    buf[total] = '\0';
    return (int)total;
}

int __cdecl ucrt_stdio_common_vsnprintf_s(uint64_t opt, char *buf, size_t cnt, size_t maxcnt,
                                          const char *fmt, void *loc, va_list ap)
{
    PF_SINK s;
    size_t total, limit;
    int trunc_mode = (maxcnt == (size_t)-1);
    (void)loc;

    if (!buf && cnt == 0 && maxcnt == 0) {
        return 0;
    }

    if (!buf || cnt == 0 || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    limit = cnt - 1;
    if (!trunc_mode && maxcnt < limit) {
        limit = maxcnt;
    }

    ucrt_mzero(&s, sizeof(s));
    s.nbuf = buf;
    s.cap = limit;
    total = pf_core(&s, opt, fmt, NULL, ap);

    if (total <= limit) {
        buf[total] = '\0';
        return (int)total;
    }

    if (trunc_mode || maxcnt < cnt) {
        buf[limit] = '\0';
        return -1;
    }

    buf[0] = '\0';
    *ucrt_errno_ptr() = U_ERANGE;
    return -1;
}

int __cdecl ucrt_stdio_common_vswprintf(uint64_t opt, wchar_t *buf, size_t cnt, const wchar_t *fmt,
                                        void *loc, va_list ap)
{
    PF_SINK s;
    size_t total;
    (void)loc;

    if (!fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    if (!buf) {
        if (cnt == 0) {
            ucrt_mzero(&s, sizeof(s));
            s.is_wide = 1;
            total = pf_core(&s, opt, NULL, fmt, ap);
            return (int)total;
        }

        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_mzero(&s, sizeof(s));
    s.is_wide = 1;
    s.is_file = 0;
    s.wbuf = buf;

    if (opt & U_PF_STANDARD_SNPRINTF) {
        s.cap = (cnt > 0) ? (cnt - 1) : 0;
        total = pf_core(&s, opt, NULL, fmt, ap);

        if (cnt > 0) {
            buf[(total < cnt) ? total : (cnt - 1)] = L'\0';
        }

        return (int)total;
    }

    if (opt & U_PF_LEGACY_VSPRINTF_NULL_TERM) {
        s.cap = cnt;

        total = pf_core(&s, opt, NULL, fmt, ap);
        if (total < cnt) {
            buf[total] = L'\0';
            return (int)total;
        }

        if (total == cnt) {
            return (int)total;
        }

        return -1;
    }

    if (cnt == 0) {
        return -2;
    }

    s.cap = cnt - 1;

    total = pf_core(&s, opt, NULL, fmt, ap);
    if (total < cnt) {
        buf[total] = L'\0';
        return (int)total;
    }

    buf[cnt - 1] = L'\0';
    return -2;
}

int __cdecl ucrt_stdio_common_vswprintf_s(uint64_t opt, wchar_t *buf, size_t cnt,
                                          const wchar_t *fmt, void *loc, va_list ap)
{
    PF_SINK s;
    size_t total;
    (void)loc;

    if (!buf || cnt == 0 || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    ucrt_mzero(&s, sizeof(s));
    s.is_wide = 1;
    s.wbuf = buf;
    s.cap = cnt - 1;

    total = pf_core(&s, opt, NULL, fmt, ap);
    if (total >= cnt) {
        buf[0] = L'\0';
        *ucrt_errno_ptr() = U_ERANGE;
        return -1;
    }

    buf[total] = L'\0';
    return (int)total;
}

int __cdecl ucrt_stdio_common_vsnwprintf_s(uint64_t opt, wchar_t *buf, size_t cnt, size_t maxcnt,
                                           const wchar_t *fmt, void *loc, va_list ap)
{
    PF_SINK s;
    size_t total, limit;
    int trunc_mode = (maxcnt == (size_t)-1);
    (void)loc;

    if (!buf && cnt == 0 && maxcnt == 0) {
        return 0;
    }

    if (!buf || cnt == 0 || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    limit = cnt - 1;
    if (!trunc_mode && maxcnt < limit) {
        limit = maxcnt;
    }

    ucrt_mzero(&s, sizeof(s));
    s.is_wide = 1;
    s.wbuf = buf;
    s.cap = limit;
    total = pf_core(&s, opt, NULL, fmt, ap);

    if (total <= limit) {
        buf[total] = L'\0';
        return (int)total;
    }

    if (trunc_mode || maxcnt < cnt) {
        buf[limit] = L'\0';
        return -1;
    }

    buf[0] = L'\0';
    *ucrt_errno_ptr() = U_ERANGE;
    return -1;
}

/* ---- Printf Convenience Wrappers ---- */

int __cdecl ucrt_vfprintf(UCRT_FILE *f, const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vfprintf(0, f, fmt, NULL, ap);
}

int __cdecl ucrt_vprintf(const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vfprintf(0, ucrt_iob_func(1), fmt, NULL, ap);
}

int __cdecl ucrt_fprintf(UCRT_FILE *f, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vfprintf(0, f, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_printf(const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vfprintf(0, ucrt_iob_func(1), fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_vsprintf(char *buf, const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vsprintf(U_PF_LEGACY_VSPRINTF_NULL_TERM, buf, (size_t)-1, fmt, NULL,
                                      ap);
}

int __cdecl ucrt_sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vsprintf(U_PF_LEGACY_VSPRINTF_NULL_TERM, buf, (size_t)-1, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_vsprintf_s(char *buf, size_t cnt, const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vsprintf_s(0, buf, cnt, fmt, NULL, ap);
}

int __cdecl ucrt_sprintf_s(char *buf, size_t cnt, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vsprintf_s(0, buf, cnt, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_vsnprintf(char *buf, size_t cnt, const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vsprintf(U_PF_STANDARD_SNPRINTF, buf, cnt, fmt, NULL, ap);
}

int __cdecl ucrt_snprintf(char *buf, size_t cnt, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vsprintf(U_PF_STANDARD_SNPRINTF, buf, cnt, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt__vsnprintf(char *buf, size_t cnt, const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vsprintf(U_PF_LEGACY_VSPRINTF_NULL_TERM, buf, cnt, fmt, NULL, ap);
}

int __cdecl ucrt__snprintf(char *buf, size_t cnt, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vsprintf(U_PF_LEGACY_VSPRINTF_NULL_TERM, buf, cnt, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt__vsnprintf_s(char *buf, size_t cnt, size_t maxcnt, const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vsnprintf_s(0, buf, cnt, maxcnt, fmt, NULL, ap);
}

int __cdecl ucrt__snprintf_s(char *buf, size_t cnt, size_t maxcnt, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vsnprintf_s(0, buf, cnt, maxcnt, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt__vscprintf(const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vsprintf(U_PF_STANDARD_SNPRINTF, NULL, 0, fmt, NULL, ap);
}

int __cdecl ucrt_vswprintf(wchar_t *buf, size_t cnt, const wchar_t *fmt, va_list ap)
{
    int r = ucrt_stdio_common_vswprintf(U_PF_LEGACY_WIDE_SPECIFIERS, buf, cnt, fmt, NULL, ap);
    return (r < 0) ? -1 : r;
}

int __cdecl ucrt_swprintf(wchar_t *buf, size_t cnt, const wchar_t *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_vswprintf(buf, cnt, fmt, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_vswprintf_s(wchar_t *buf, size_t cnt, const wchar_t *fmt, va_list ap)
{
    return ucrt_stdio_common_vswprintf_s(U_PF_LEGACY_WIDE_SPECIFIERS, buf, cnt, fmt, NULL, ap);
}

int __cdecl ucrt_swprintf_s(wchar_t *buf, size_t cnt, const wchar_t *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vswprintf_s(U_PF_LEGACY_WIDE_SPECIFIERS, buf, cnt, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt__vsnwprintf(wchar_t *buf, size_t cnt, const wchar_t *fmt, va_list ap)
{
    return ucrt_stdio_common_vswprintf(U_PF_LEGACY_VSPRINTF_NULL_TERM | U_PF_LEGACY_WIDE_SPECIFIERS,
                                       buf, cnt, fmt, NULL, ap);
}

int __cdecl ucrt__snwprintf(wchar_t *buf, size_t cnt, const wchar_t *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vswprintf(U_PF_LEGACY_VSPRINTF_NULL_TERM | U_PF_LEGACY_WIDE_SPECIFIERS,
                                    buf, cnt, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt__vscwprintf(const wchar_t *fmt, va_list ap)
{
    return ucrt_stdio_common_vswprintf(U_PF_STANDARD_SNPRINTF | U_PF_LEGACY_WIDE_SPECIFIERS, NULL,
                                       0, fmt, NULL, ap);
}

int __cdecl ucrt_vfwprintf(UCRT_FILE *f, const wchar_t *fmt, va_list ap)
{
    return ucrt_stdio_common_vfwprintf(U_PF_LEGACY_WIDE_SPECIFIERS, f, fmt, NULL, ap);
}

int __cdecl ucrt_fwprintf(UCRT_FILE *f, const wchar_t *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vfwprintf(U_PF_LEGACY_WIDE_SPECIFIERS, f, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_vwprintf(const wchar_t *fmt, va_list ap)
{
    return ucrt_stdio_common_vfwprintf(U_PF_LEGACY_WIDE_SPECIFIERS, ucrt_iob_func(1), fmt, NULL,
                                       ap);
}

int __cdecl ucrt_wprintf(const wchar_t *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vfwprintf(U_PF_LEGACY_WIDE_SPECIFIERS, ucrt_iob_func(1), fmt, NULL, ap);
    va_end(ap);
    return r;
}

/* ============================================================================
 * SECTION 4: UCRT __stdio_common_* Scanf Engine
 * ========================================================================== */

typedef struct _SF_SRC {
    int is_wide;
    int is_file;
    UCRT_FILE *file;
    const char *nstr;
    const wchar_t *wstr;
    size_t max_len;
    size_t pos;
    size_t chars_read;
    int hit_eof;
} SF_SRC;

static int sf_getc(SF_SRC *src)
{
    if (src->is_file) {
        if (src->is_wide) {
            ucrt_wint_t wc = fgetwc_nolock(src->file);
            if (wc == UCRT_WEOF) {
                src->hit_eof = 1;
                return -1;
            }

            src->chars_read++;
            return (int)wc;
        } else {
            int c = ucrt_fgetc_nolock(src->file);
            if (c == UCRT_EOF) {
                src->hit_eof = 1;
                return -1;
            }

            src->chars_read++;
            return c;
        }
    } else {
        if (src->pos >= src->max_len) {
            src->hit_eof = 1;
            return -1;
        }

        if (src->is_wide) {
            wchar_t wc = src->wstr[src->pos];
            if (wc == L'\0') {
                src->hit_eof = 1;
                return -1;
            }

            src->pos++;
            src->chars_read++;
            return (int)(uint16_t)wc;
        } else {
            unsigned char c = (unsigned char)src->nstr[src->pos];
            if (c == 0) {
                src->hit_eof = 1;
                return -1;
            }

            src->pos++;
            src->chars_read++;
            return (int)c;
        }
    }
}

static void sf_ungetc(SF_SRC *src, int c)
{
    if (c < 0) {
        return;
    }

    if (src->is_file) {
        if (src->is_wide) {
            ungetwc_nolock((ucrt_wint_t)c, src->file);
        } else {
            ungetc_nolock(c, src->file);
        }
    } else {
        if (src->pos > 0) {
            src->pos--;
        }
    }

    if (src->chars_read > 0) {
        src->chars_read--;
    }
}

static int sf_isspace(int c)
{
    return (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f');
}

static int sf_digit_val(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }

    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 10;
    }

    if (c >= 'A' && c <= 'Z') {
        return c - 'A' + 10;
    }

    return -1;
}

static int sf_scanset_match(int ch, const char *nfmt, const wchar_t *wfmt, size_t start, size_t end,
                            int negate)
{
    int is_wide = (wfmt != NULL);
    int matched = 0;
    size_t i = start;

    while (i < end) {
        int c1 = is_wide ? (int)(uint16_t)wfmt[i] : (int)(unsigned char)nfmt[i];

        if (i + 2 < end) {
            int dash = is_wide ? (int)(uint16_t)wfmt[i + 1] : (int)(unsigned char)nfmt[i + 1];
            if (dash == '-') {
                int c2 = is_wide ? (int)(uint16_t)wfmt[i + 2] : (int)(unsigned char)nfmt[i + 2];
                int lo = (c1 <= c2) ? c1 : c2;

                int hi = (c1 <= c2) ? c2 : c1;
                if (ch >= lo && ch <= hi) {
                    matched = 1;
                    break;
                }

                i += 3;
                continue;
            }
        }

        if (ch == c1) {
            matched = 1;
            break;
        }

        i++;
    }
    return negate ? !matched : matched;
}

static void sf_store_int(va_list *ap, int len_mod, uint64_t val, int is_signed)
{
    (void)is_signed;

    if (len_mod == PF_LEN_HH) {
        *va_arg(*ap, unsigned char *) = (unsigned char)val;
    } else if (len_mod == PF_LEN_H) {
        *va_arg(*ap, unsigned short *) = (unsigned short)val;
    } else if (len_mod == PF_LEN_LL) {
        *va_arg(*ap, uint64_t *) = val;
    } else if (len_mod == PF_LEN_L) {
        *va_arg(*ap, unsigned long *) = (unsigned long)val;
    } else {
        *va_arg(*ap, unsigned int *) = (unsigned int)val;
    }
}

static int sf_numbuf_push(char **buf, size_t *cap, size_t *pos, char *stack_buf, char ch)
{
    if (*pos + 1 >= *cap) {
        size_t new_cap = (*cap) * 2;
        char *nb;

        if (new_cap <= *cap) {
            return 0;
        }

        if (*buf == stack_buf) {
            nb = (char *)ucrt_malloc(new_cap);
            if (!nb) {
                return 0;
            }

            ucrt_mcopy(nb, stack_buf, *pos);
        } else {
            nb = (char *)ucrt_realloc(*buf, new_cap);
            if (!nb) {
                return 0;
            }
        }

        *buf = nb;
        *cap = new_cap;
    }

    (*buf)[(*pos)++] = ch;
    return 1;
}

static int sf_core(SF_SRC *src, uint64_t opt, const char *nfmt, const wchar_t *wfmt, va_list ap)
{
    int is_wide_fmt = (wfmt != NULL);
    int secure = (opt & U_SF_SECURE_CRT) != 0;
    int assigned = 0;
    int any_input_fail = 0;
    size_t fidx = 0;

    for (;;) {
        int fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx] : (int)(unsigned char)nfmt[fidx];
        if (fch == 0) {
            break;
        }

        /* Whitespace in format matches 0+ whitespace chars */
        if (sf_isspace(fch)) {
            int c;
            fidx++;
            for (;;) {
                c = sf_getc(src);
                if (c < 0) {
                    break;
                }

                if (!sf_isspace(c)) {
                    sf_ungetc(src, c);
                    break;
                }
            }
            continue;
        }

        /* Literal character match */
        if (fch != '%') {
            int c = sf_getc(src);
            fidx++;

            if (c < 0) {
                any_input_fail = 1;
                break;
            }

            if (c != fch) {
                sf_ungetc(src, c);
                break;
            }

            continue;
        }

        /* Parse conversion specification */
        fidx++;
        {
            int suppress = 0;
            int has_width = 0;
            size_t width = 0;
            int len_mod = PF_LEN_NONE;
            int conv;

            fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx] : (int)(unsigned char)nfmt[fidx];
            if (fch == '*') {
                suppress = 1;
                fidx++;
                fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx] : (int)(unsigned char)nfmt[fidx];
            }

            while (fch >= '0' && fch <= '9') {
                has_width = 1;
                width = width * 10 + (size_t)(fch - '0');
                fidx++;
                fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx] : (int)(unsigned char)nfmt[fidx];
            }

            /* Length modifiers */
            if (fch == 'h') {
                fidx++;

                fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx] : (int)(unsigned char)nfmt[fidx];
                if (fch == 'h') {
                    len_mod = PF_LEN_HH;
                    fidx++;
                } else {
                    len_mod = PF_LEN_H;
                }
            } else if (fch == 'l') {
                fidx++;

                fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx] : (int)(unsigned char)nfmt[fidx];
                if (fch == 'l') {
                    len_mod = PF_LEN_LL;
                    fidx++;
                } else {
                    len_mod = PF_LEN_L;
                }
            } else if (fch == 'I') {
                int c1 = is_wide_fmt ? (int)(uint16_t)wfmt[fidx + 1]
                                     : (int)(unsigned char)nfmt[fidx + 1];

                int c2 = c1 ? (is_wide_fmt ? (int)(uint16_t)wfmt[fidx + 2]
                                           : (int)(unsigned char)nfmt[fidx + 2])
                            : 0;
                if (c1 == '6' && c2 == '4') {
                    len_mod = PF_LEN_LL;
                    fidx += 3;
                } else if (c1 == '3' && c2 == '2') {
                    len_mod = PF_LEN_NONE;
                    fidx += 3;
                } else {
                    len_mod = PF_LEN_LL;
                    fidx += 1;
                }
            } else if (fch == 'j' || fch == 'z' || fch == 't') {
                len_mod = PF_LEN_LL;
                fidx++;
            } else if (fch == 'L') {
                len_mod = PF_LEN_LD;
                fidx++;
            } else if (fch == 'w') {
                len_mod = PF_LEN_W;
                fidx++;
            }

            conv = is_wide_fmt ? (int)(uint16_t)wfmt[fidx] : (int)(unsigned char)nfmt[fidx];
            if (conv == 0) {
                break;
            }

            fidx++;

            /* %n: store chars read without consuming input */
            if (conv == 'n') {
                if (!suppress) {
                    sf_store_int(&ap, len_mod, (uint64_t)src->chars_read, 1);
                }

                continue;
            }

            /* Skip leading whitespace for all specifiers except c, C, [ */
            if (conv != 'c' && conv != 'C' && conv != '[') {
                int c;
                for (;;) {
                    c = sf_getc(src);
                    if (c < 0) {
                        break;
                    }

                    if (!sf_isspace(c)) {
                        sf_ungetc(src, c);
                        break;
                    }
                }
            }

            if (conv == '%') {
                int c = sf_getc(src);
                if (c < 0) {
                    any_input_fail = 1;
                    break;
                }

                if (c != '%') {
                    sf_ungetc(src, c);
                    break;
                }

                continue;
            }

            /* Integer and pointer conversions */
            if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'o' || conv == 'x' ||
                conv == 'X' || conv == 'p') {
                size_t maxw = has_width ? width : (size_t)-1;
                size_t used = 0;
                int c, neg = 0, base, got_digit = 0;
                uint64_t acc = 0;

                c = sf_getc(src);
                if (c < 0) {
                    any_input_fail = 1;
                    break;
                }

                if (used < maxw && (c == '+' || c == '-')) {
                    neg = (c == '-');
                    used++;
                    c = (used < maxw) ? sf_getc(src) : -1;
                }

                if (conv == 'd' || conv == 'u') {
                    base = 10;
                } else if (conv == 'o') {
                    base = 8;
                } else if (conv == 'x' || conv == 'X' || conv == 'p') {
                    base = 16;
                } else {
                    base = 0;
                }

                /* Optional 0 / 0x prefix */
                if (c == '0' && used < maxw && (base == 0 || base == 16)) {
                    used++;
                    got_digit = 1;

                    if (used < maxw) {
                        int c2 = sf_getc(src);
                        if (c2 == 'x' || c2 == 'X') {
                            base = 16;
                            got_digit = 0;
                            used++;
                            c = (used < maxw) ? sf_getc(src) : -1;
                        } else {
                            if (base == 0) {
                                base = 8;
                            }

                            c = c2;
                        }
                    } else {
                        c = -1;
                    }
                } else if (base == 0) {
                    base = 10;
                }

                while (c >= 0 && used < maxw) {
                    int dv = sf_digit_val(c);
                    if (dv < 0 || dv >= base) {
                        sf_ungetc(src, c);
                        break;
                    }

                    acc = acc * (uint64_t)base + (uint64_t)dv;
                    got_digit = 1;
                    used++;
                    c = (used < maxw) ? sf_getc(src) : -1;
                }

                if (!got_digit) {
                    break;
                }

                if (neg) {
                    acc = (uint64_t)(-(int64_t)acc);
                }

                if (!suppress) {
                    if (conv == 'p') {
                        *va_arg(ap, void **) = (void *)(uintptr_t)acc;
                    } else {
                        sf_store_int(&ap, len_mod, acc, (conv == 'd' || conv == 'i'));
                    }

                    assigned++;
                }

                continue;
            }

            /* Floating-point conversions */
            if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' ||
                conv == 'G' || conv == 'a' || conv == 'A') {
                char stack_num[256];
                char *numbuf = stack_num;
                size_t ncap = sizeof(stack_num);
                size_t maxw = has_width ? width : (size_t)-1;
                size_t used = 0, npos = 0;
                int c, has_dot = 0, has_exp = 0, is_hex = 0, got_digit = 0, got_exp_digit = 0;
                int parse_ok = 0, oom = 0;
                int is_double =
                    (len_mod == PF_LEN_L || len_mod == PF_LEN_LL || len_mod == PF_LEN_LD);
                char *endp = NULL;
                double dval = 0.0;
                float fval = 0.0f;

                c = sf_getc(src);
                if (c < 0) {
                    any_input_fail = 1;
                    break;
                }

                if (used < maxw && (c == '+' || c == '-')) {
                    if (!sf_numbuf_push(&numbuf, &ncap, &npos, stack_num, (char)c)) {
                        oom = 1;
                    }

                    used++;
                    c = (used < maxw) ? sf_getc(src) : -1;
                }

                /* Check inf/nan */
                if (c >= 0 && (c == 'i' || c == 'I' || c == 'n' || c == 'N')) {
                    while (c >= 0 && used < maxw) {
                        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '(' || c == ')') {
                            if (!sf_numbuf_push(&numbuf, &ncap, &npos, stack_num, (char)c)) {
                                oom = 1;
                            }

                            used++;
                            c = (used < maxw) ? sf_getc(src) : -1;
                        } else {
                            sf_ungetc(src, c);
                            break;
                        }
                    }
                    numbuf[npos] = '\0';

                    if (!oom) {
                        if (is_double) {
                            dval = ucrt_strtod(numbuf, &endp);
                        } else {
                            fval = ucrt_strtof(numbuf, &endp);
                        }

                        if (endp != numbuf) {
                            parse_ok = 1;
                        }
                    }
                } else {
                    /* Check 0x hex float */
                    if (c == '0' && used < maxw) {
                        if (!sf_numbuf_push(&numbuf, &ncap, &npos, stack_num, '0')) {
                            oom = 1;
                        }

                        got_digit = 1;
                        used++;

                        c = (used < maxw) ? sf_getc(src) : -1;
                        if (c == 'x' || c == 'X') {
                            is_hex = 1;
                            got_digit = 0;

                            if (!sf_numbuf_push(&numbuf, &ncap, &npos, stack_num, (char)c)) {
                                oom = 1;
                            }

                            used++;
                            c = (used < maxw) ? sf_getc(src) : -1;
                        }
                    }

                    while (c >= 0 && used < maxw) {
                        int ok = 0;

                        if (c >= '0' && c <= '9') {
                            ok = 1;

                            if (has_exp) {
                                got_exp_digit = 1;
                            } else {
                                got_digit = 1;
                            }
                        } else if (is_hex && !has_exp &&
                                   ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                            ok = 1;
                            got_digit = 1;
                        } else if (c == '.' && !has_dot && !has_exp) {
                            has_dot = 1;
                            ok = 1;
                        } else if (!has_exp && got_digit &&
                                   ((!is_hex && (c == 'e' || c == 'E')) ||
                                    (is_hex && (c == 'p' || c == 'P')))) {
                            has_exp = 1;

                            if (!sf_numbuf_push(&numbuf, &ncap, &npos, stack_num, (char)c)) {
                                oom = 1;
                            }

                            used++;

                            c = (used < maxw) ? sf_getc(src) : -1;
                            if (c >= 0 && used < maxw && (c == '+' || c == '-')) {
                                if (!sf_numbuf_push(&numbuf, &ncap, &npos, stack_num, (char)c)) {
                                    oom = 1;
                                }

                                used++;
                                c = (used < maxw) ? sf_getc(src) : -1;
                            }

                            continue;
                        }

                        if (!ok) {
                            sf_ungetc(src, c);
                            break;
                        }

                        if (!sf_numbuf_push(&numbuf, &ncap, &npos, stack_num, (char)c)) {
                            oom = 1;
                        }

                        used++;
                        c = (used < maxw) ? sf_getc(src) : -1;
                    }

                    numbuf[npos] = '\0';

                    if (!oom && got_digit && (!has_exp || got_exp_digit)) {
                        if (is_double) {
                            dval = ucrt_strtod(numbuf, &endp);
                        } else {
                            fval = ucrt_strtof(numbuf, &endp);
                        }

                        if (endp != numbuf) {
                            parse_ok = 1;
                        }
                    }
                }

                if (numbuf != stack_num) {
                    ucrt_free(numbuf);
                }

                if (!parse_ok) {
                    break;
                }

                if (!suppress) {
                    if (is_double) {
                        *va_arg(ap, double *) = dval;
                    } else {
                        *va_arg(ap, float *) = fval;
                    }

                    assigned++;
                }

                continue;
            }

            /* Character, string, and scanset conversions */
            if (conv == 'c' || conv == 'C' || conv == 's' || conv == 'S' || conv == '[') {
                int is_wide_arg;
                void *dst = NULL;
                unsigned int bufsize = 0xFFFFFFFFu;
                size_t count = 0;

                if (len_mod == PF_LEN_L || len_mod == PF_LEN_W) {
                    is_wide_arg = 1;
                } else if (len_mod == PF_LEN_H) {
                    is_wide_arg = 0;
                } else if (is_wide_fmt) {
                    int legacy = (opt & U_SF_LEGACY_WIDE_SPECIFIERS) != 0;
                    is_wide_arg = (conv == 'C' || conv == 'S') ? !legacy : legacy;
                } else {
                    is_wide_arg = (conv == 'C' || conv == 'S') ? 1 : 0;
                }

                if (!suppress) {
                    dst = va_arg(ap, void *);

                    if (secure) {
                        bufsize = va_arg(ap, unsigned int);
                    }

                    if (!dst || bufsize == 0) {
                        *ucrt_errno_ptr() = U_EINVAL;
                        break;
                    }
                }

                if (conv == 'c' || conv == 'C') {
                    size_t need = has_width ? width : 1;
                    if (!suppress && secure && need > (size_t)bufsize) {
                        if (is_wide_arg) {
                            ((wchar_t *)dst)[0] = L'\0';
                        } else {
                            ((char *)dst)[0] = '\0';
                        }

                        *ucrt_errno_ptr() = U_ERANGE;
                        break;
                    }

                    while (count < need) {
                        int c = sf_getc(src);
                        if (c < 0) {
                            if (count == 0) {
                                any_input_fail = 1;
                            }

                            break;
                        }

                        if (!suppress) {
                            if (is_wide_arg) {
                                ((wchar_t *)dst)[count] = (wchar_t)c;
                            } else {
                                ((char *)dst)[count] = (char)c;
                            }
                        }

                        count++;
                    }

                    if (count < need) {
                        break;
                    }

                    if (!suppress) {
                        assigned++;
                    }

                    continue;
                }

                if (conv == 's' || conv == 'S') {
                    size_t maxw = has_width ? width : (size_t)-1;
                    size_t limit = (!suppress && secure) ? ((size_t)bufsize - 1) : (size_t)-1;
                    int overflow = 0;

                    for (;;) {
                        int c;

                        if (count >= maxw) {
                            break;
                        }

                        c = sf_getc(src);
                        if (c < 0) {
                            if (count == 0) {
                                any_input_fail = 1;
                            }

                            break;
                        }

                        if (sf_isspace(c)) {
                            sf_ungetc(src, c);
                            break;
                        }

                        if (!suppress) {
                            if (count >= limit) {
                                overflow = 1;
                                break;
                            }

                            if (is_wide_arg) {
                                ((wchar_t *)dst)[count] = (wchar_t)c;
                            } else {
                                ((char *)dst)[count] = (char)c;
                            }
                        }

                        count++;
                    }

                    if (overflow) {
                        if (is_wide_arg) {
                            ((wchar_t *)dst)[0] = L'\0';
                        } else {
                            ((char *)dst)[0] = '\0';
                        }

                        *ucrt_errno_ptr() = U_ERANGE;
                        break;
                    }

                    if (count == 0) {
                        break;
                    }

                    if (!suppress) {
                        if (is_wide_arg) {
                            ((wchar_t *)dst)[count] = L'\0';
                        } else {
                            ((char *)dst)[count] = '\0';
                        }

                        assigned++;
                    }

                    continue;
                }

                /* Scanset %[...] */
                {
                    int negate = 0;
                    size_t ss_start, ss_end;
                    size_t maxw = has_width ? width : (size_t)-1;
                    size_t limit = (!suppress && secure) ? ((size_t)bufsize - 1) : (size_t)-1;
                    int overflow = 0;

                    fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx] : (int)(unsigned char)nfmt[fidx];
                    if (fch == '^') {
                        negate = 1;
                        fidx++;
                        fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx]
                                          : (int)(unsigned char)nfmt[fidx];
                    }

                    ss_start = fidx;

                    if (fch == ']') {
                        /* Leading ']' is a literal member of the scanset */
                        fidx++;
                    }

                    for (;;) {
                        fch = is_wide_fmt ? (int)(uint16_t)wfmt[fidx]
                                          : (int)(unsigned char)nfmt[fidx];
                        if (fch == 0 || fch == ']') {
                            break;
                        }

                        fidx++;
                    }
                    ss_end = fidx;

                    if (fch == ']') {
                        fidx++;
                    }

                    for (;;) {
                        int c;

                        if (count >= maxw) {
                            break;
                        }

                        c = sf_getc(src);
                        if (c < 0) {
                            if (count == 0) {
                                any_input_fail = 1;
                            }

                            break;
                        }

                        if (!sf_scanset_match(c, nfmt, wfmt, ss_start, ss_end, negate)) {
                            sf_ungetc(src, c);
                            break;
                        }

                        if (!suppress) {
                            if (count >= limit) {
                                overflow = 1;
                                break;
                            }

                            if (is_wide_arg) {
                                ((wchar_t *)dst)[count] = (wchar_t)c;
                            } else {
                                ((char *)dst)[count] = (char)c;
                            }
                        }

                        count++;
                    }

                    if (overflow) {
                        if (is_wide_arg) {
                            ((wchar_t *)dst)[0] = L'\0';
                        } else {
                            ((char *)dst)[0] = '\0';
                        }

                        *ucrt_errno_ptr() = U_ERANGE;
                        break;
                    }

                    if (count == 0) {
                        break;
                    }

                    if (!suppress) {
                        if (is_wide_arg) {
                            ((wchar_t *)dst)[count] = L'\0';
                        } else {
                            ((char *)dst)[count] = '\0';
                        }

                        assigned++;
                    }

                    continue;
                }
            }

            /* Unknown specifier */
            break;
        }
    }

    if (assigned == 0 && any_input_fail) {
        return UCRT_EOF;
    }

    return assigned;
}

/* ---- Exported __stdio_common_* Scanf Functions ---- */

int __cdecl ucrt_stdio_common_vsscanf(uint64_t opt, const char *buf, size_t cnt, const char *fmt,
                                      void *loc, va_list ap)
{
    SF_SRC src;
    (void)loc;

    if (!buf || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    ucrt_mzero(&src, sizeof(src));
    src.is_wide = 0;
    src.is_file = 0;
    src.nstr = buf;
    src.max_len = cnt;
    return sf_core(&src, opt, fmt, NULL, ap);
}

int __cdecl ucrt_stdio_common_vfscanf(uint64_t opt, UCRT_FILE *f, const char *fmt, void *loc,
                                      va_list ap)
{
    SF_SRC src;
    int r;
    (void)loc;

    if (!f || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    ucrt_mzero(&src, sizeof(src));
    src.is_wide = 0;
    src.is_file = 1;
    src.file = f;

    ucrt_lock_file(f);
    r = sf_core(&src, opt, fmt, NULL, ap);
    ucrt_unlock_file(f);
    return r;
}

int __cdecl ucrt_stdio_common_vswscanf(uint64_t opt, const wchar_t *buf, size_t cnt,
                                       const wchar_t *fmt, void *loc, va_list ap)
{
    SF_SRC src;
    (void)loc;

    if (!buf || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    ucrt_mzero(&src, sizeof(src));
    src.is_wide = 1;
    src.is_file = 0;
    src.wstr = buf;
    src.max_len = cnt;
    return sf_core(&src, opt, NULL, fmt, ap);
}

int __cdecl ucrt_stdio_common_vfwscanf(uint64_t opt, UCRT_FILE *f, const wchar_t *fmt, void *loc,
                                       va_list ap)
{
    SF_SRC src;
    int r;
    (void)loc;

    if (!f || !fmt) {
        *ucrt_errno_ptr() = U_EINVAL;
        return UCRT_EOF;
    }

    ucrt_mzero(&src, sizeof(src));
    src.is_wide = 1;
    src.is_file = 1;
    src.file = f;

    ucrt_lock_file(f);
    r = sf_core(&src, opt, NULL, fmt, ap);
    ucrt_unlock_file(f);
    return r;
}

/* ---- Scanf Convenience Wrappers ---- */

int __cdecl ucrt_vsscanf(const char *buf, const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vsscanf(0, buf, (size_t)-1, fmt, NULL, ap);
}

int __cdecl ucrt_sscanf(const char *buf, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vsscanf(0, buf, (size_t)-1, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_vfscanf(UCRT_FILE *f, const char *fmt, va_list ap)
{
    return ucrt_stdio_common_vfscanf(0, f, fmt, NULL, ap);
}

int __cdecl ucrt_fscanf(UCRT_FILE *f, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vfscanf(0, f, fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_scanf(const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vfscanf(0, ucrt_iob_func(0), fmt, NULL, ap);
    va_end(ap);
    return r;
}

int __cdecl ucrt_vswscanf(const wchar_t *buf, const wchar_t *fmt, va_list ap)
{
    return ucrt_stdio_common_vswscanf(U_SF_LEGACY_WIDE_SPECIFIERS, buf, (size_t)-1, fmt, NULL, ap);
}

int __cdecl ucrt_swscanf(const wchar_t *buf, const wchar_t *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = ucrt_stdio_common_vswscanf(U_SF_LEGACY_WIDE_SPECIFIERS, buf, (size_t)-1, fmt, NULL, ap);
    va_end(ap);
    return r;
}

/* disktest.c - file system test on a real, writable volume.

   Usage:   disktest <directory>          create <directory> (need not exist),
                                          test, remove everything again
            disktest -big <file>          verify a big image-tool file (below)
            disktest -mkbig <file> <MB>   create such a file (for native tests)
   Output:  disktest: <what> ok           one line per group of checks
            disktest: wrote 9 MB at <x> MB/s, read at <y> MB/s
            disktest: PASS                or   disktest: FAIL <reason>

   Directory mode: files of 0, 1, 4095, 4096, 4097 bytes, 1 MB and 9 MB with
   position-dependent pseudo-random contents, written and read back in
   different chunk sizes; append, overwrite in the middle, seek past the end
   (gap reads as zeros), SetEndOfFile shrink/extend (extension reads as
   zeros), two files grown alternately (fragmented), attributes, MoveFileA,
   FindFirstFileA/FindNextFileA listing, error codes 2/3/80/145/183, delete
   everything and compare GetDiskFreeSpaceExA with the start (1 MB slack).
   Every check compares against an in-memory model of each file.

   Big-file format (size S): at each multiple o of 64 MiB with o+8 <= S-8 the
   8 bytes at o are the little-endian u64 o + 0x0123456789ABCDEF; the last 8
   bytes are S; every other byte is zero. */
#define TEST_NAME "disktest"
#include "ptest.h"

#define MB       (1024ull * 1024)
#define BUFSZ    (4 * MB)
#define BIGMAGIC 0x0123456789ABCDEFull
#define STEP64M  0x4000000ull

static u8 *g_buf, *g_exp; /* BUFSZ each */
static char g_dir[MAX_PATH], g_p1[MAX_PATH], g_p2[MAX_PATH];

/* ---------- position-dependent contents and file models ---------- */
static u64 mix64(u64 x)
{
    x ^= x >> 31;
    x *= 0x7FB5D329728EA185ull;
    x ^= x >> 27;
    x *= 0x81DADEF4BC2DD44Dull;
    x ^= x >> 33;
    return x;
}

static void zero(u8 *b, u64 n)
{
    __stosq((unsigned __int64 *)b, 0, (size_t)(n / 8));
    for (b += n & ~7ull, n &= 7; n; n--) {
        *b++ = 0;
    }
}

/* Byte at file offset p is byte (p & 7) of the little-endian word w(p >> 3). */
#define WORD(seed, q) mix64((q) ^ (u64)(seed) << 40)
static void fill(u8 *b, u32 seed, u64 pos, u64 n) /* seed 0 = zeros */
{
    u64 i = 0;

    if (!seed) {
        zero(b, n);
        return;
    }

    for (; i < n && ((pos + i) & 7); i++) {
        b[i] = (u8)(WORD(seed, (pos + i) >> 3) >> ((pos + i) & 7) * 8);
    }
    for (; i + 8 <= n; i += 8) {
        *(u64 UNALIGNED *)(b + i) = WORD(seed, (pos + i) >> 3);
    }
    for (; i < n; i++) {
        b[i] = (u8)(WORD(seed, (pos + i) >> 3) >> ((pos + i) & 7) * 8);
    }
}

/* Index of the first difference, n if none (word-wise). */
static u64 first_diff(const u8 *a, const u8 *b, u64 n)
{
    u64 i = 0;
    for (; i + 8 <= n; i += 8) {
        if (*(const u64 UNALIGNED *)(a + i) != *(const u64 UNALIGNED *)(b + i)) {
            break;
        }
    }
    for (; i < n; i++) {
        if (a[i] != b[i]) {
            return i;
        }
    }
    return n;
}

typedef struct {
    u64 start, end;
    u32 seed;
} Seg;
typedef struct {
    const char *name;
    u64 size;
    int nseg;
    Seg seg[8];
} FileM;

enum { F_EMPTY, F_ONE, F_4095, F_4096, F_4097, F_1M, F_9M, F_FRAGA, F_FRAGB, NF };
static FileM g_f[NF] = {
    {"Empty.bin"},          {"One.bin"},   {"A4095.dat"},
    {"A4096.dat"},          {"A4097.dat"}, {"Mega1.bin"},
    {"Nine Megabytes.bin"}, {"FragA.bin"}, {"FragB.bin"},
};
#define SUBDIR "Sub Dir"

static void m_write(FileM *m, u64 pos, u64 n, u32 seed)
{
    if (m->nseg == 8) {
        die("model full");
    }

    m->seg[m->nseg].start = pos;
    m->seg[m->nseg].end = pos + n;
    m->seg[m->nseg++].seed = seed;

    if (pos + n > m->size) {
        m->size = pos + n;
    }
}

static void m_trunc(FileM *m, u64 size)
{
    int i;
    for (i = 0; i < m->nseg; i++) {
        if (m->seg[i].end > size) {
            m->seg[i].end = size;
        }

        if (m->seg[i].start > size) {
            m->seg[i].start = size;
        }
    }
    m->size = size;
}

static void expect(const FileM *m, u64 pos, u64 n, u8 *out) /* later segments win */
{
    int i;
    fill(out, 0, pos, n);
    for (i = 0; i < m->nseg; i++) {
        u64 a = m->seg[i].start > pos ? m->seg[i].start : pos;

        u64 b = m->seg[i].end < pos + n ? m->seg[i].end : pos + n;
        if (a < b) {
            fill(out + (a - pos), m->seg[i].seed, a, b - a);
        }
    }
}

/* ---------- Win32 wrappers that FAIL on error ---------- */
static char *path(char *dst, const char *name)
{
    sfmt(dst, MAX_PATH, "%s\\%s", g_dir, name);
    return dst;
}

static HANDLE fopen_(const char *p, DWORD access, DWORD disp)
{
    HANDLE h = CreateFileA(p, access, FILE_SHARE_READ, NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        die("CreateFileA(%s) error %u", p, GetLastError());
    }

    return h;
}

static void wr(HANDLE h, const void *b, u64 n)
{
    DWORD w = 0;
    if (!WriteFile(h, b, (DWORD)n, &w, NULL) || w != n) {
        die("WriteFile(%U bytes) wrote %u, error %u", n, w, GetLastError());
    }
}

static u64 rd(HANDLE h, void *b, u64 n) /* until n bytes or EOF */
{
    u64 got = 0;
    DWORD r;
    while (got < n) {
        if (!ReadFile(h, (u8 *)b + got, (DWORD)(n - got), &r, NULL)) {
            die("ReadFile error %u", GetLastError());
        }

        if (r == 0) {
            break;
        }

        got += r;
    }
    return got;
}

static u64 seek(HANDLE h, i64 off, DWORD how)
{
    LARGE_INTEGER d, np;
    d.QuadPart = off;

    if (!SetFilePointerEx(h, d, &np, how)) {
        die("SetFilePointerEx(%D, %u) error %u", off, how, GetLastError());
    }

    return (u64)np.QuadPart;
}

static u64 fsize(HANDLE h)
{
    LARGE_INTEGER s;

    if (!GetFileSizeEx(h, &s)) {
        die("GetFileSizeEx error %u", GetLastError());
    }

    return (u64)s.QuadPart;
}

static void expect_err(BOOL failed, DWORD want, const char *what)
{
    DWORD e = GetLastError();

    if (!failed) {
        die("%s succeeded, expected error %u", what, want);
    }

    if (e != want) {
        die("%s: error %u, expected %u", what, e, want);
    }
}

static u64 disk_free(const char *root)
{
    ULARGE_INTEGER avail, total, freeb;

    if (!GetDiskFreeSpaceExA(root, &avail, &total, &freeb)) {
        die("GetDiskFreeSpaceExA error %u", GetLastError());
    }

    return freeb.QuadPart;
}

static const u32 wchunk[] = {65536, 1, 4095, 131077, 512, 1048576, 3000, 7};
static const u32 rchunk[] = {4096, 13, 100000, 65536, 1048576, 1, 8191};

/* Create file i with m->size bytes of `seed`, written in chunks wchunk[k..]. */
static void write_file(int i, u32 seed, int k)
{
    FileM *m = &g_f[i];
    u64 pos = 0, n, size = m->size;
    HANDLE h = fopen_(path(g_p1, m->name), GENERIC_WRITE, CREATE_ALWAYS);
    m->nseg = 0;
    m->size = 0;

    if (size) {
        m_write(m, 0, size, seed);
    }

    for (; pos < size; pos += n, k++) {
        n = wchunk[k % 8] < size - pos ? wchunk[k % 8] : size - pos;
        fill(g_buf, seed, pos, n);
        wr(h, g_buf, n);
    }

    if (fsize(h) != size) {
        die("%s: size %U on the write handle, expected %U", m->name, fsize(h), size);
    }

    if (!FlushFileBuffers(h)) {
        die("FlushFileBuffers error %u", GetLastError());
    }

    CloseHandle(h);
}

/* Read file `p` completely in chunks rchunk[k..] and compare with model m. */
static void verify(const char *p, const FileM *m, int k)
{
    HANDLE h = fopen_(p, GENERIC_READ, OPEN_EXISTING);
    u64 pos = 0, n, got, i, sz = fsize(h);

    if (sz != m->size) {
        die("%s: GetFileSizeEx %U, expected %U", p, sz, m->size);
    }

    for (; pos < m->size; pos += n, k++) {
        n = rchunk[k % 7] < m->size - pos ? rchunk[k % 7] : m->size - pos;

        got = rd(h, g_buf, n);
        if (got != n) {
            die("%s: read %U bytes at %U, expected %U", p, got, pos, n);
        }

        expect(m, pos, n, g_exp);

        if ((i = first_diff(g_buf, g_exp, n)) < n) {
            die("%s: byte at offset %U is %x, expected %x", p, pos + i, g_buf[i], g_exp[i]);
        }
    }

    if (rd(h, g_buf, 16) != 0) {
        die("%s: data after the end of the file", p);
    }

    CloseHandle(h);
}

/* Big 9 MB file: generate everything first so the timing is I/O only. */
static void nine_mb(u8 *big)
{
    FileM *m = &g_f[F_9M];
    u64 pos, n, i, t0, tw, tr, size = 9 * MB;
    int k = 0;
    HANDLE h;
    fill(big, 99, 0, size);
    m->nseg = 0;
    m->size = 0;
    m_write(m, 0, size, 99);
    t0 = now_us();
    h = fopen_(path(g_p1, m->name), GENERIC_WRITE, CREATE_ALWAYS);
    for (pos = 0; pos < size; pos += n, k++) {
        n = wchunk[k % 8] < size - pos ? wchunk[k % 8] : size - pos;
        wr(h, big + pos, n);
    }

    if (!FlushFileBuffers(h)) {
        die("FlushFileBuffers error %u", GetLastError());
    }

    CloseHandle(h);
    tw = now_us() - t0 + 1;
    zero(big, size);
    t0 = now_us();
    h = fopen_(g_p1, GENERIC_READ, OPEN_EXISTING);
    for (pos = 0, k = 3; pos < size; pos += n, k++) {
        n = rchunk[k % 7] < size - pos ? rchunk[k % 7] : size - pos;
        if (rd(h, big + pos, n) != n) {
            die("%s: short read at %U", g_p1, pos);
        }
    }
    CloseHandle(h);
    tr = now_us() - t0 + 1;
    for (pos = 0; pos < size; pos += BUFSZ) {
        n = size - pos < BUFSZ ? size - pos : BUFSZ;
        expect(m, pos, n, g_exp);

        if ((i = first_diff(big + pos, g_exp, n)) < n) {
            die("%s: byte at offset %U is %x, expected %x", g_p1, pos + i, big[pos + i], g_exp[i]);
        }
    }
    say("wrote 9 MB at %F MB/s, read at %F MB/s", 900000000ull / tw, 900000000ull / tr);
}

static void list_dir(const char *pattern, const int *want, int nwant, int want_sub)
{
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA(pattern, &fd);
    int seen[NF] = {0}, sub = 0, i;

    if (f == INVALID_HANDLE_VALUE) {
        die("FindFirstFileA(%s) error %u", pattern, GetLastError());
    }

    do {
        u64 sz = (u64)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        int isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

        if (!lstrcmpA(fd.cFileName, ".") || !lstrcmpA(fd.cFileName, "..")) {
            if (!isdir) {
                die("'%s' listed without the directory attribute", fd.cFileName);
            }

            continue;
        }

        if (want_sub && !lstrcmpA(fd.cFileName, SUBDIR)) {
            if (!isdir || sub++) {
                die("'%s' listed twice or without the directory attribute", SUBDIR);
            }

            continue;
        }

        for (i = 0; i < nwant; i++) {
            if (!lstrcmpA(fd.cFileName, g_f[want[i]].name)) {
                break;
            }
        }

        if (i == nwant) {
            die("unexpected name '%s' in %s", fd.cFileName, pattern);
        }

        if (seen[i]++) {
            die("'%s' listed twice", fd.cFileName);
        }

        if (isdir) {
            die("file '%s' has the directory attribute", fd.cFileName);
        }

        if (sz != g_f[want[i]].size) {
            die("'%s' listed with size %U, expected %U", fd.cFileName, sz, g_f[want[i]].size);
        }
    } while (FindNextFileA(f, &fd));

    if (GetLastError() != ERROR_NO_MORE_FILES) {
        die("FindNextFileA ended with error %u, expected 18", GetLastError());
    }

    FindClose(f);
    for (i = 0; i < nwant; i++) {
        if (!seen[i]) {
            die("'%s' missing from the listing", g_f[want[i]].name);
        }
    }

    if (want_sub && !sub) {
        die("'%s' missing from the listing", SUBDIR);
    }
}

static void dir_mode(void)
{
    char root[4] = "C:\\", *rootp = NULL;
    u64 free0, free1, i, diff;
    DWORD a;
    HANDLE h;
    static const int all[] = {F_EMPTY, F_4095, F_4096, F_4097, F_1M, F_9M, F_FRAGA, F_FRAGB};
    int moved = F_ONE;
    u8 *big;

    if (g_dir[0] && g_dir[1] == ':') {
        root[0] = g_dir[0];
        rootp = root;
    }

    free0 = disk_free(rootp);
    say("%U MB free on the volume", free0 / MB);

    if (!CreateDirectoryA(g_dir, NULL)) {
        WIN32_FIND_DATAA fd;
        HANDLE f;

        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            die("CreateDirectoryA(%s) error %u", g_dir, GetLastError());
        }

        f = FindFirstFileA(path(g_p1, "*"), &fd); /* an existing directory must be empty */
        if (f != INVALID_HANDLE_VALUE) {
            do {
                if (lstrcmpA(fd.cFileName, ".") && lstrcmpA(fd.cFileName, "..")) {
                    die("%s exists and is not empty", g_dir);
                }
            } while (FindNextFileA(f, &fd));
            FindClose(f);
        }
    }

    expect_err(!CreateDirectoryA(g_dir, NULL), ERROR_ALREADY_EXISTS,
               "CreateDirectoryA on an existing directory");

    if (!CreateDirectoryA(path(g_p1, SUBDIR), NULL)) {
        die("CreateDirectoryA(%s) error %u", g_p1, GetLastError());
    }

    a = GetFileAttributesA(g_p1);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
        die("%s: attributes %x", g_p1, a);
    }

    say("directories created ok");

    g_f[F_ONE].size = 1;
    g_f[F_4095].size = 4095;
    g_f[F_4096].size = 4096;
    g_f[F_4097].size = 4097;
    g_f[F_1M].size = MB;
    for (i = F_EMPTY; i <= F_1M; i++) {
        write_file((int)i, (u32)(i + 1) * 11, (int)i);
    }

    big = (u8 *)VirtualAlloc(NULL, 9 * MB, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!big) {
        die("VirtualAlloc(9 MB) failed");
    }

    nine_mb(big);
    VirtualFree(big, 0, MEM_RELEASE);
    for (i = F_EMPTY; i <= F_9M; i++) {
        verify(path(g_p1, g_f[i].name), &g_f[i], (int)i + 2);
    }
    say("7 files of 0 B .. 9 MB written and read back ok");

    h = fopen_(path(g_p1, g_f[F_4097].name), GENERIC_WRITE, OPEN_EXISTING);
    if (seek(h, 0, FILE_END) != 4097) {
        die("append: FILE_END position wrong");
    }

    fill(g_buf, 201, 4097, 5000);
    wr(h, g_buf, 5000);
    CloseHandle(h);
    m_write(&g_f[F_4097], 4097, 5000, 201);
    verify(g_p1, &g_f[F_4097], 0);
    say("append ok");

    h = fopen_(path(g_p1, g_f[F_1M].name), GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
    seek(h, 300000, FILE_BEGIN);
    fill(g_buf, 202, 300000, 10000);
    wr(h, g_buf, 10000);
    seek(h, 4090, FILE_BEGIN);
    fill(g_buf, 203, 4090, 20);
    wr(h, g_buf, 20);
    m_write(&g_f[F_1M], 300000, 10000, 202);
    m_write(&g_f[F_1M], 4090, 20, 203);

    if (seek(h, 0, FILE_CURRENT) != 4110) {
        die("file position after the overwrite wrong");
    }

    seek(h, 299990, FILE_BEGIN); /* read back through the same handle */

    if (rd(h, g_buf, 10020) != 10020) {
        die("read on a read/write handle failed");
    }

    expect(&g_f[F_1M], 299990, 10020, g_exp);

    if ((i = first_diff(g_buf, g_exp, 10020)) < 10020) {
        die("overwrite: read-back through the same handle differs at %U", 299990 + i);
    }

    CloseHandle(h);
    verify(g_p1, &g_f[F_1M], 4);
    say("overwrite in the middle ok");

    h = fopen_(path(g_p1, g_f[F_ONE].name), GENERIC_WRITE, OPEN_EXISTING);
    if (seek(h, 100000, FILE_BEGIN) != 100000) {
        die("SetFilePointerEx past the end: wrong position");
    }

    fill(g_buf, 204, 100000, 100);
    wr(h, g_buf, 100);

    if (seek(h, 0, FILE_CURRENT) != 100100 || seek(h, -50, FILE_END) != 100050) {
        die("SetFilePointerEx FILE_CURRENT/FILE_END wrong");
    }

    CloseHandle(h);
    m_write(&g_f[F_ONE], 100000, 100, 204);
    verify(g_p1, &g_f[F_ONE], 1);
    say("seek past the end and write ok (gap reads as zeros)");

    h = fopen_(path(g_p1, g_f[F_1M].name), GENERIC_WRITE, OPEN_EXISTING);
    seek(h, 700001, FILE_BEGIN);

    if (!SetEndOfFile(h)) {
        die("SetEndOfFile (shrink) error %u", GetLastError());
    }

    if (fsize(h) != 700001) {
        die("size after shrinking %U", fsize(h));
    }

    CloseHandle(h);
    m_trunc(&g_f[F_1M], 700001);
    verify(g_p1, &g_f[F_1M], 5);
    h = fopen_(g_p1, GENERIC_WRITE, OPEN_EXISTING);
    seek(h, 2000000, FILE_BEGIN);

    if (!SetEndOfFile(h)) {
        die("SetEndOfFile (extend) error %u", GetLastError());
    }

    CloseHandle(h);
    m_trunc(&g_f[F_1M], 2000000);
    verify(g_p1, &g_f[F_1M], 6);
    say("SetEndOfFile shrink and extend ok (extension reads as zeros)");

    {
        HANDLE ha = fopen_(path(g_p1, g_f[F_FRAGA].name), GENERIC_WRITE, CREATE_ALWAYS);
        HANDLE hb = fopen_(path(g_p2, g_f[F_FRAGB].name), GENERIC_WRITE, CREATE_ALWAYS);
        u64 pa = 0, pb = 0, n;
        for (i = 0; i < 48; i++) {
            n = 1000 + (i * 7919) % 12000;
            fill(g_buf, 301, pa, n);
            wr(ha, g_buf, n);
            pa += n;
            n = 1000 + (i * 104729) % 9000;
            fill(g_buf, 302, pb, n);
            wr(hb, g_buf, n);
            pb += n;

            if (i % 8 == 7 && (!FlushFileBuffers(ha) || !FlushFileBuffers(hb))) {
                die("FlushFileBuffers error %u", GetLastError());
            }
        }
        CloseHandle(ha);
        CloseHandle(hb);
        m_write(&g_f[F_FRAGA], 0, pa, 301);
        m_write(&g_f[F_FRAGB], 0, pb, 302);
        verify(g_p1, &g_f[F_FRAGA], 0);
        verify(g_p2, &g_f[F_FRAGB], 3);
        /* Backward random seeks on a fragmented FAT-chained file (Finding 15). */
        ha = fopen_(g_p1, GENERIC_READ, OPEN_EXISTING);
        for (i = 0; i < 8; i++) {
            u64 pos = (pa * (u64)(7 - i)) / 8;
            u64 k = pa - pos < 4096 ? pa - pos : 4096;
            seek(ha, (i64)pos, FILE_BEGIN);
            rd(ha, g_buf, k);
            expect(&g_f[F_FRAGA], pos, k, g_exp);

            if (first_diff(g_buf, g_exp, k) != k) {
                die("FragA backward seek mismatch at %U", pos);
            }
        }
        CloseHandle(ha);
        say("two files grown alternately (%U and %U bytes) + backward seeks ok", pa, pb);
    }

    a = GetFileAttributesA(path(g_p1, g_f[F_4096].name));
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) {
        die("GetFileAttributesA(file) = %x", a);
    }

    a = GetFileAttributesA(g_dir);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
        die("GetFileAttributesA(dir) = %x", a);
    }

    expect_err(GetFileAttributesA(path(g_p1, "No Such File.bin")) == INVALID_FILE_ATTRIBUTES,
               ERROR_FILE_NOT_FOUND, "GetFileAttributesA(missing)");
    say("GetFileAttributesA ok");

    if (!MoveFileA(path(g_p1, g_f[F_ONE].name), path(g_p2, "Renamed One.bin"))) {
        die("MoveFileA (rename) error %u", GetLastError());
    }

    expect_err(GetFileAttributesA(g_p1) == INVALID_FILE_ATTRIBUTES, ERROR_FILE_NOT_FOUND,
               "old name after MoveFileA");
    verify(g_p2, &g_f[F_ONE], 2);

    if (!MoveFileA(g_p2, path(g_p1, SUBDIR "\\Moved.bin"))) {
        die("MoveFileA (into sub-directory) error %u", GetLastError());
    }

    verify(g_p1, &g_f[F_ONE], 3);
    g_f[F_ONE].name = "Moved.bin";
    expect_err(!MoveFileA(path(g_p1, g_f[F_4095].name), path(g_p2, g_f[F_4096].name)),
               ERROR_ALREADY_EXISTS, "MoveFileA onto an existing file");
    say("MoveFileA rename and move into the sub-directory ok");

    list_dir(path(g_p1, "*"), all, 8, 1);
    list_dir(path(g_p1, SUBDIR "\\*"), &moved, 1, 0);
    say("FindFirstFileA/FindNextFileA listings ok");

    expect_err(CreateFileA(path(g_p1, "No Such File.bin"), GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE,
               ERROR_FILE_NOT_FOUND, "opening a missing file");
    expect_err(CreateFileA(path(g_p1, "No Such Dir\\x.bin"), GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE,
               ERROR_PATH_NOT_FOUND, "opening a file in a missing directory");
    expect_err(CreateFileA(path(g_p1, g_f[F_4096].name), GENERIC_WRITE, 0, NULL, CREATE_NEW, 0,
                           NULL) == INVALID_HANDLE_VALUE,
               ERROR_FILE_EXISTS, "CREATE_NEW on an existing file");
    expect_err(!RemoveDirectoryA(g_dir), ERROR_DIR_NOT_EMPTY,
               "RemoveDirectoryA on a non-empty directory");
    expect_err(!DeleteFileA(path(g_p1, "No Such File.bin")), ERROR_FILE_NOT_FOUND,
               "DeleteFileA(missing)");
    /* CreateFile dispositions: GetLastError() distinguishes new vs existing. */
    path(g_p1, "Disp.bin");

    h = CreateFileA(g_p1, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE || GetLastError() != 0) {
        die("OPEN_ALWAYS new: h=%p err=%u", h, GetLastError());
    }

    CloseHandle(h);

    h = CreateFileA(g_p1, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE || GetLastError() != 0) {
        die("OPEN_EXISTING: h=%p err=%u", h, GetLastError());
    }

    CloseHandle(h);

    h = CreateFileA(g_p1, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE || GetLastError() != ERROR_ALREADY_EXISTS) {
        die("OPEN_ALWAYS existing: h=%p err=%u", h, GetLastError());
    }

    CloseHandle(h);

    h = CreateFileA(g_p1, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE || GetLastError() != ERROR_ALREADY_EXISTS) {
        die("CREATE_ALWAYS existing: h=%p err=%u", h, GetLastError());
    }

    CloseHandle(h);

    h = CreateFileA(g_p1, GENERIC_WRITE, 0, NULL, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE || GetLastError() != 0) {
        die("TRUNCATE_EXISTING: h=%p err=%u", h, GetLastError());
    }

    CloseHandle(h);

    if (!DeleteFileA(g_p1)) {
        die("DeleteFileA(Disp.bin) error %u", GetLastError());
    }

    say("error codes 2, 3, 80, 145 and CreateFile dispositions ok");

    for (i = 0; i < 8; i++) {
        if (!DeleteFileA(path(g_p1, g_f[all[i]].name))) {
            die("DeleteFileA(%s) error %u", g_p1, GetLastError());
        }
    }

    if (!DeleteFileA(path(g_p1, SUBDIR "\\Moved.bin"))) {
        die("DeleteFileA(%s) error %u", g_p1, GetLastError());
    }

    if (GetFileAttributesA(path(g_p1, g_f[F_9M].name)) != INVALID_FILE_ATTRIBUTES) {
        die("%s still there after DeleteFileA", g_p1);
    }

    if (!RemoveDirectoryA(path(g_p1, SUBDIR))) {
        die("RemoveDirectoryA(%s) error %u", g_p1, GetLastError());
    }

    if (!RemoveDirectoryA(g_dir)) {
        die("RemoveDirectoryA(%s) error %u", g_dir, GetLastError());
    }

    if (GetFileAttributesA(g_dir) != INVALID_FILE_ATTRIBUTES) {
        die("%s still there after RemoveDirectoryA", g_dir);
    }

    free1 = disk_free(rootp);

    diff = free1 > free0 ? free1 - free0 : free0 - free1;
    if (diff > MB) {
        die("free space %U bytes before, %U after (difference %U KB)", free0, free1, diff / 1024);
    }

    say("files and directories removed, free space back to the start (difference %U KB) ok",
        diff / 1024);
}

/* ---------- big-file mode ---------- */
static void big_expect(u64 S, u64 pos, u64 n, u8 *out)
{
    u64 o, i, v;
    zero(out, n);
    for (o = pos / STEP64M * STEP64M; o < pos + n; o += STEP64M) {
        if (o + 8 > S - 8) {
            break;
        }

        for (i = 0, v = o + BIGMAGIC; i < 8; i++, v >>= 8) {
            if (o + i >= pos && o + i < pos + n) {
                out[o + i - pos] = (u8)v;
            }
        }
    }
    for (i = 0, v = S; i < 8; i++, v >>= 8) {
        if (S - 8 + i >= pos && S - 8 + i < pos + n) {
            out[S - 8 + i - pos] = (u8)v;
        }
    }
}

static void big_check(HANDLE h, const char *p, u64 S, u64 pos, u64 n)
{
    u64 i, got;

    if (pos + n > S) {
        n = S - pos;
    }

    seek(h, (i64)pos, FILE_BEGIN);

    got = rd(h, g_buf, n);
    if (got != n) {
        die("%s: read %U bytes at offset %X, expected %U", p, got, pos, n);
    }

    big_expect(S, pos, n, g_exp);

    if ((i = first_diff(g_buf, g_exp, n)) < n) {
        die("%s: byte at offset 0x%X is %x, expected %x", p, pos + i, g_buf[i], g_exp[i]);
    }
}

static void big_mode(const char *p)
{
    HANDLE h = fopen_(p, GENERIC_READ, OPEN_EXISTING);
    u64 S = fsize(h), o, k = 0;
    say("%s is %U bytes", p, S);

    if (S < 16) {
        die("file too small");
    }

    for (o = 0; o + 8 <= S - 8; o += STEP64M, k++) {
        big_check(h, p, S, o, 4096);
    }
    big_check(h, p, S, S >= 4096 ? S - 4096 : 0, 4096);
    seek(h, (i64)S, FILE_BEGIN);

    if (rd(h, g_buf, 16) != 0) {
        die("ReadFile at the end of the file returned data");
    }

    say("%U markers and the trailer ok", k);

    if (S >= 3 * MB) {
        big_check(h, p, S, MB + 12345, MB);
        say("1 MB of zeros at 0x%X ok", MB + 12345);
    }

    o = 4096 * MB + 32 * MB + 777;
    if (S >= o + MB) {
        big_check(h, p, S, o, MB);
        say("1 MB of zeros at 0x%X (above 4 GB) ok", o);
    }

    o = 4096 * MB - 2 * MB;
    if (S >= o + 4 * MB) {
        big_check(h, p, S, o, 4 * MB);
        say("4 MB block across the 4 GB boundary ok");
    } else {
        say("file smaller than 4 GB + 2 MB: no check above 4 GB");
    }

    CloseHandle(h);
}

static void mkbig(const char *p, u64 mb)
{
    u64 S = mb * MB + 100, o, v, k = 0;
    HANDLE h = fopen_(p, GENERIC_WRITE, CREATE_ALWAYS);
    for (o = 0; o + 8 <= S - 8; o += STEP64M, k++) {
        v = o + BIGMAGIC;
        seek(h, (i64)o, FILE_BEGIN);
        wr(h, &v, 8);
    }
    seek(h, (i64)(S - 8), FILE_BEGIN);
    wr(h, &S, 8);
    CloseHandle(h);
    say("created %s: %U bytes, %U markers", p, S, k);
}

/* Writes without end: for a check that stops the system while a program writes (the kernel
   reload, tests/suite/dev_checks.py). The file starts again at 64 MB. */
static void loop_mode(const char *p)
{
    static u8 blk[64 * 1024];
    HANDLE h = fopen_(p, GENERIC_WRITE, CREATE_ALWAYS);
    say("writing %s until stopped", p);
    for (u64 n = 0;; n++) {
        if (n && n % 1024 == 0) {
            seek(h, 0, FILE_BEGIN);

            if (!SetEndOfFile(h)) {
                die("SetEndOfFile error %u", GetLastError());
            }
        }

        fill(blk, 7, n * sizeof blk, sizeof blk);
        wr(h, blk, sizeof blk);
    }
}

void entry(void)
{
    int n = get_args(), len;
    u64 mb;

    g_buf = (u8 *)VirtualAlloc(NULL, 2 * BUFSZ, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_buf) {
        die("VirtualAlloc failed");
    }

    g_exp = g_buf + BUFSZ;

    if (n == 2 && !lstrcmpA(g_argv[0], "-big")) {
        big_mode(g_argv[1]);
    } else if (n == 3 && !lstrcmpA(g_argv[0], "-mkbig") && parse_num(g_argv[2], 1, &mb) && mb) {
        mkbig(g_argv[1], mb);
    } else if (n == 2 && !lstrcmpA(g_argv[0], "-loop")) {
        loop_mode(g_argv[1]);
    } else if (n == 1 && g_argv[0][0] != '-') {
        lstrcpyA(g_dir, g_argv[0]);
        len = lstrlenA(g_dir);
        while (len > 3 && g_dir[len - 1] == '\\') {
            g_dir[--len] = 0;
        }
        dir_mode();
    } else {
        die("usage: disktest <dir> | -big <file> | -mkbig <file> <MB> | -loop <file>");
    }

    pass();
}

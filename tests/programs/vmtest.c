/* vmtest.c - committed memory that gets its pages on first use, and file
   views that are read on first use.

       vmtest                   committed memory (below)
       vmtest map <file>        a read-only view of <file>, which may be larger
                                than the RAM (below)
       vmtest mapall <file>     a child process maps <file> and two of its
                                threads read every byte of the view
       vmtest spawn <n>         start and wait for <n> processes (hello.exe):
                                median time, for measurements

   Committed memory: committing more memory than is free fails at once
   (ERROR_NOT_ENOUGH_MEMORY); a large commit takes no memory until a page is
   used (GlobalMemoryStatusEx: ullAvailPhys stays, ullAvailPageFile drops),
   then one 2 MB block (inside whole 2 MB blocks) or one 4 KB page (elsewhere);
   VirtualQuery, VirtualProtect, VirtualFree MEM_DECOMMIT of unused pages
   take no memory; VirtualLock gives the pages memory; system calls write
   into and read from pages not used before (GetModuleFileNameA, ReadFile,
   GetCurrentDirectoryA, MultiByteToWideChar); four threads that increment a
   counter in every page of the same unused memory at the same time leave
   each counter at 4 (no page given twice); all memory and commit come back.

   File views: MapViewOfFile takes no memory for the file's data; bytes at
   chosen offsets equal ReadFile's (the last byte of the file too); a system
   call reads from a view page not used before (MultiByteToWideChar, lstrlenA);
   UnmapViewOfFile gives the memory back.
   Prints "vmtest: PASS" or "vmtest: FAIL ...". */
#define TEST_NAME "vmtest"
#include "ptest.h"

#define KB        1024ull
#define MB        (1024ull * 1024)
#define PG        4096ull
#define SLACK     (256 * KB) /* other activity in the system meanwhile */
#define END_SLACK (16 * MB)  /* thread stacks a process may keep for reuse */

static void status(MEMORYSTATUSEX *m)
{
    m->dwLength = sizeof(*m);

    if (!GlobalMemoryStatusEx(m)) {
        die("GlobalMemoryStatusEx error %u", GetLastError());
    }
}

static u64 avail_phys(void)
{
    MEMORYSTATUSEX m;
    status(&m);
    return m.ullAvailPhys;
}

static u64 avail_commit(void)
{
    MEMORYSTATUSEX m;
    status(&m);
    return m.ullAvailPageFile;
}

/* Bytes of physical memory used since `before` (0 if it went up). */
static u64 used_since(u64 before)
{
    u64 now = avail_phys();
    return before > now ? before - now : 0;
}

static u64 query(const void *p, DWORD *state, DWORD *prot)
{
    MEMORY_BASIC_INFORMATION mi;

    if (VirtualQuery(p, &mi, sizeof(mi)) != sizeof(mi)) {
        die("VirtualQuery(%X) error %u", (u64)(ULONG_PTR)p, GetLastError());
    }

    *state = mi.State;
    *prot = mi.Protect;
    return (u64)mi.RegionSize;
}

static u8 *valloc(u64 bytes)
{
    u8 *p = (u8 *)VirtualAlloc(NULL, (SIZE_T)bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) {
        die("VirtualAlloc(%U KB) error %u", bytes / KB, GetLastError());
    }

    return p;
}

/* ------------------------------------------------- threads on the same pages */

typedef struct Hammer {
    u8 *base;
    u64 bytes;
    HANDLE go;
} Hammer;

static DWORD WINAPI hammer(LPVOID p)
{
    const Hammer *h = (const Hammer *)p;
    WaitForSingleObject(h->go, INFINITE);
    for (u64 o = 0; o < h->bytes; o += PG) {
        InterlockedIncrement((volatile LONG *)(h->base + o + 64));
    }
    return 0;
}

/* nt threads increment a counter in each page of [base, base + bytes), all
   released at the same moment; every counter must end at nt. */
static void same_pages(const char *what, u8 *base, u64 bytes)
{
    enum { NT = 4 };
    HANDLE th[NT];

    Hammer h = {base, bytes, CreateEventA(NULL, TRUE, FALSE, NULL)};
    if (!h.go) {
        die("CreateEvent error %u", GetLastError());
    }

    for (int i = 0; i < NT; i++) {
        if (!(th[i] = CreateThread(NULL, 0, hammer, &h, 0, NULL))) {
            die("CreateThread error %u", GetLastError());
        }
    }
    Sleep(20);
    SetEvent(h.go);

    if (WaitForMultipleObjects(NT, th, TRUE, 120000) != WAIT_OBJECT_0) {
        die("%s: threads did not end", what);
    }

    for (int i = 0; i < NT; i++) {
        CloseHandle(th[i]);
    }
    CloseHandle(h.go);
    for (u64 o = 0; o < bytes; o += PG) {
        const volatile LONG *c = (const volatile LONG *)(base + o + 64);
        if (*c != NT) {
            die("%s: counter of page %U is %d, expected %d", what, o / PG, (int)*c, NT);
        }

        if (((const volatile u64 *)(base + o))[0] || ((const volatile u64 *)(base + o))[511]) {
            die("%s: page %U is not zero around the counter", what, o / PG);
        }
    }
}

/* ------------------------------------------------------- committed memory */

static void commit_mode(void)
{
    MEMORYSTATUSEX m0;
    DWORD st, pr, old;
    u64 c, p0, c0, t0, t1, used, big, lo, p_start, c_start;
    u8 *r, *s, *q;
    char path[300], cwd[300];
    HANDLE f;
    DWORD n;

    status(&m0);
    say("%U MB RAM, %U MB free, %U MB can be committed", (u64)(m0.ullTotalPhys / MB),
        (u64)(m0.ullAvailPhys / MB), (u64)(m0.ullAvailPageFile / MB));

    if (m0.ullAvailPageFile > m0.ullAvailPhys) {
        die("more can be committed than is free");
    }

    p_start = m0.ullAvailPhys;
    c_start = m0.ullAvailPageFile;

    /* more than can be committed: refused at once */
    big = m0.ullAvailPageFile + 64 * MB;
    SetLastError(0);

    if (VirtualAlloc(NULL, (SIZE_T)big, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
        die("VirtualAlloc of %U MB with %U MB free succeeded", big / MB,
            (u64)(m0.ullAvailPageFile / MB));
    }

    if (GetLastError() != ERROR_NOT_ENOUGH_MEMORY) {
        die("VirtualAlloc of too much: error %u, expected 8", GetLastError());
    }

    say("commit of %U MB with %U MB free refused (error 8) ok", big / MB,
        (u64)(m0.ullAvailPageFile / MB));

    /* half of what can be committed: no memory until used */
    c = (m0.ullAvailPageFile / 2) & ~(2 * MB - 1);
    if (c < 96 * MB) {
        die("only %U MB can be committed", c / MB);
    }

    p0 = avail_phys();
    c0 = avail_commit();
    t0 = now_us();
    r = valloc(c);
    t1 = now_us();

    used = used_since(p0);
    if (used > SLACK) {
        die("commit of %U MB used %U KB of memory", c / MB, used / KB);
    }

    if (c0 - avail_commit() + SLACK < c) {
        die("commit of %U MB: can be committed only dropped by %U MB", c / MB,
            (c0 - avail_commit()) / MB);
    }

    if (query(r, &st, &pr) != c || st != MEM_COMMIT || pr != PAGE_READWRITE) {
        die("VirtualQuery of the unused commit: size %X state %x protect %x", query(r, &st, &pr),
            st, pr);
    }

    say("commit of %U MB in %U us used %U KB ok", c / MB, t1 - t0, used / KB);

    q = r + c / 2 + 3 * PG + 5; /* inside a whole 2 MB block */
    if (*(volatile u8 *)q) {
        die("a committed byte is not zero");
    }

    *(volatile u8 *)q = 0x5A;

    used = used_since(p0);
    if (used < 2 * MB - SLACK || used > 2 * MB + SLACK) {
        die("one byte of %U MB written: %U KB used, expected 2048", c / MB, used / KB);
    }

    say("one byte written: %U KB used ok", used / KB);

    /* VirtualProtect, VirtualQuery, VirtualFree MEM_DECOMMIT of unused pages */
    lo = (u64)(ULONG_PTR)r + 4 * MB;
    p0 = avail_phys();

    if (!VirtualProtect((void *)(ULONG_PTR)lo, (SIZE_T)(8 * MB + 3 * PG), PAGE_READONLY, &old) ||
        old != PAGE_READWRITE) {
        die("VirtualProtect of unused pages: error %u, old %x", GetLastError(), old);
    }

    if (query((void *)(ULONG_PTR)(lo + 5 * MB), &st, &pr) < 3 * MB || st != MEM_COMMIT ||
        pr != PAGE_READONLY) {
        die("VirtualQuery after VirtualProtect: state %x protect %x", st, pr);
    }

    if (((volatile u64 *)(ULONG_PTR)(lo + 8 * MB))[1] ||
        ((volatile u64 *)(ULONG_PTR)(lo + 8 * MB + 2 * PG))[511]) {
        die("a read-only committed page is not zero");
    }

    if (!VirtualFree((void *)(ULONG_PTR)(lo + 2 * MB), (SIZE_T)(4 * MB), MEM_DECOMMIT)) {
        die("VirtualFree MEM_DECOMMIT error %u", GetLastError());
    }

    if (query((void *)(ULONG_PTR)(lo + 2 * MB), &st, &pr) != 4 * MB || st != MEM_RESERVE) {
        die("VirtualQuery after MEM_DECOMMIT: state %x", st);
    }

    used = used_since(p0);
    if (used > 2 * MB + SLACK) {
        die("VirtualProtect, VirtualQuery and MEM_DECOMMIT of unused pages used %U KB", used / KB);
    }

    if (!VirtualProtect((void *)(ULONG_PTR)lo, (SIZE_T)(2 * MB), PAGE_READWRITE, &old) ||
        old != PAGE_READONLY) {
        die("VirtualProtect back: error %u, old %x", GetLastError(), old);
    }

    say("VirtualProtect, VirtualQuery, MEM_DECOMMIT of unused pages: %U KB used ok", used / KB);

    /* VirtualLock gives memory */
    p0 = avail_phys();

    if (!VirtualLock(r + 32 * MB, (SIZE_T)(6 * MB))) {
        die("VirtualLock error %u", GetLastError());
    }

    used = used_since(p0);
    if (used + SLACK < 6 * MB) {
        die("VirtualLock of 6 MB: %U KB used", used / KB);
    }

    say("VirtualLock of 6 MB: %U KB used ok", used / KB);

    /* system calls on pages not used before: 4 KB pages (a region below 2 MB) */
    s = valloc(1 * MB + 3 * PG);
    p0 = avail_phys();
    *(volatile u8 *)(s + 7 * PG) = 1;

    used = used_since(p0);
    if (used > 3 * PG + SLACK) {
        die("one byte of a 1 MB commit written: %U bytes used", used);
    }

    say("one byte of a small commit written: %U KB used ok", used / KB);

    if (!GetModuleFileNameA(NULL, (char *)(s + 9 * PG - 100), 260) ||
        !GetModuleFileNameA(NULL, path, sizeof path) ||
        lstrcmpA(path, (const char *)(s + 9 * PG - 100))) {
        die("GetModuleFileNameA into unused pages: error %u", GetLastError());
    }

    if (!GetCurrentDirectoryA(260, (char *)(s + 20 * PG - 3)) ||
        !GetCurrentDirectoryA(sizeof cwd, cwd) || lstrcmpA(cwd, (const char *)(s + 20 * PG - 3))) {
        die("GetCurrentDirectoryA into an unused page: error %u", GetLastError());
    }

    if (MultiByteToWideChar(1252, 0, (const char *)(s + 40 * PG), (int)PG, (WCHAR *)(s + 50 * PG),
                            (int)PG) != (int)PG) {
        die("MultiByteToWideChar from and to unused pages: error %u", GetLastError());
    }

    for (u64 i = 0; i < PG; i++) {
        if (((const WCHAR *)(s + 50 * PG))[i]) {
            die("MultiByteToWideChar of zero pages: char %U not 0", i);
        }
    }

    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        die("CreateFileA(%s) error %u", path, GetLastError());
    }

    if (!ReadFile(f, s + 100 * PG + 77, 64 * (DWORD)KB, &n, NULL) || n == 0) {
        die("ReadFile into unused pages: error %u", GetLastError());
    }

    if (s[100 * PG + 77] != 'M' || s[100 * PG + 78] != 'Z') {
        die("ReadFile into unused pages: no MZ header");
    }

    CloseHandle(f);
    say("system calls write into and read from unused pages ok");

    /* threads on the same unused pages: 2 MB blocks, then 4 KB pages */
    same_pages("2 MB blocks", r + 64 * MB, 16 * MB);
    q = valloc(2 * MB - 64 * KB);
    same_pages("4 KB pages", q, 2 * MB - 64 * KB);
    say("4 threads on the same unused pages ok");

    if (!VirtualFree(q, 0, MEM_RELEASE) || !VirtualFree(s, 0, MEM_RELEASE) ||
        !VirtualFree(r, 0, MEM_RELEASE)) {
        die("VirtualFree error %u", GetLastError());
    }

    for (int tries = 0;; tries++) {
        status(&m0);

        if ((m0.ullAvailPhys + END_SLACK >= p_start &&
             m0.ullAvailPageFile + END_SLACK >= c_start) ||
            tries >= 20) {
            break;
        }

        Sleep(100);
    }

    if (m0.ullAvailPhys + END_SLACK < p_start || m0.ullAvailPageFile + END_SLACK < c_start) {
        die("after VirtualFree %U MB free and %U MB can be committed, %U and %U MB before",
            (u64)(m0.ullAvailPhys / MB), (u64)(m0.ullAvailPageFile / MB), p_start / MB,
            c_start / MB);
    }

    say("memory and commit returned after VirtualFree ok");
}

/* ------------------------------------------------------------- file views */

static HANDLE open_ro(const char *path)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        die("CreateFileA(%s) error %u", path, GetLastError());
    }

    return h;
}

static u64 file_size(HANDLE h)
{
    LARGE_INTEGER sz;

    if (!GetFileSizeEx(h, &sz)) {
        die("GetFileSizeEx error %u", GetLastError());
    }

    return (u64)sz.QuadPart;
}

/* n bytes at off with ReadFile into buf. */
static void pread(HANDLE h, u64 off, u8 *buf, DWORD n)
{
    OVERLAPPED ov;
    DWORD got = 0;
    memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);

    if (!ReadFile(h, buf, n, &got, &ov) || got != n) {
        die("ReadFile of %u bytes at %U: error %u, got %u", n, off, GetLastError(), got);
    }
}

static const u8 *map_ro(HANDLE h, u64 *size)
{
    HANDLE m = CreateFileMappingA(h, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!m) {
        die("CreateFileMappingA error %u", GetLastError());
    }

    const u8 *v = (const u8 *)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    if (!v) {
        die("MapViewOfFile error %u", GetLastError());
    }

    CloseHandle(m);
    *size = file_size(h);
    return v;
}

static void map_mode(const char *path)
{
    static u8 buf[4096];
    static WCHAR wbuf[4096];
    u64 size, p0, t0, t1, used, offs[8];
    MEMORYSTATUSEX m0;
    HANDLE h = open_ro(path);
    status(&m0);
    p0 = avail_phys();
    t0 = now_us();
    const u8 *v = map_ro(h, &size);
    t1 = now_us();

    used = used_since(p0);
    if (used > SLACK) {
        die("MapViewOfFile of %U MB used %U KB", size / MB, used / KB);
    }

    say("view of %U MB (%U MB RAM) mapped in %U us, %U KB used ok", size / MB,
        (u64)(m0.ullTotalPhys / MB), t1 - t0, used / KB);

    if (size < 3 * PG) {
        die("%s is too small", path);
    }

    /* a system call reads view pages not used before */
    u64 mo = (size / 3) & ~(PG - 1);
    if (MultiByteToWideChar(1252, 0, (const char *)v + mo, (int)PG, wbuf, (int)PG) != (int)PG) {
        die("MultiByteToWideChar from the view: error %u", GetLastError());
    }

    pread(h, mo, buf, (DWORD)PG);
    for (u64 i = 0; i < PG; i++) {
        if (wbuf[i] != buf[i]) {
            die("MultiByteToWideChar from the view at %U: char %x, file byte %x", mo + i, wbuf[i],
                buf[i]);
        }
    }
    u64 lo = (size / 5 * 4) & ~(PG - 1);
    int len = lstrlenA((const char *)v + lo);
    pread(h, lo, buf, (DWORD)PG);
    for (int i = 0; i < len && i < (int)PG; i++) {
        if (!buf[i]) {
            die("lstrlenA from the view at %U: %d, but the file has a 0 at %d", lo, len, i);
        }
    }

    if (len < (int)PG && buf[len]) {
        die("lstrlenA from the view at %U: %d, the file byte there is %x", lo, len, buf[len]);
    }

    say("system calls read view pages not used before ok");

    /* bytes at offsets spread over the file (64 MB markers of big.bin among them) */
    offs[0] = 0;
    offs[1] = 64 * MB < size - 16 ? 64 * MB : size / 7;
    offs[2] = size / 2 + 12345;
    offs[3] = (size / 3) & ~(64 * MB - 1);
    offs[4] = size - 4096 > 4096 ? size - 4096 - 333 : 0;
    offs[5] = size - 16;
    offs[6] = (4ull << 30) < size - 64 ? (4ull << 30) - 24 : size / 11;
    offs[7] = size - 8;
    p0 = avail_phys();
    for (int k = 0; k < 8; k++) {
        u64 o = offs[k], n = size - o < 8 ? size - o : 8;
        pread(h, o, buf, (DWORD)n);
        for (u64 i = 0; i < n; i++) {
            if (v[o + i] != buf[i]) {
                die("view byte at %U is %x, ReadFile gives %x", o + i, v[o + i], buf[i]);
            }
        }
    }

    used = used_since(p0);
    if (used > 8 * 512 * KB + SLACK) {
        die("reading 8 places of the view used %U KB", used / KB);
    }

    say("bytes at 8 offsets (the last byte too) equal ReadFile, %U KB used ok", used / KB);

    p0 = avail_phys();

    if (!UnmapViewOfFile(v)) {
        die("UnmapViewOfFile error %u", GetLastError());
    }

    CloseHandle(h);

    if (avail_phys() + 512 * KB < p0 + used) {
        die("UnmapViewOfFile gave back only %U of %U KB", (avail_phys() - p0) / KB, used / KB);
    }

    say("UnmapViewOfFile gave the memory back ok");
}

/* --------------------------------------------- every byte, two threads */

typedef struct Reader {
    const u8 *v, *ref;
    u64 size, bad;
} Reader;

static DWORD WINAPI reader(LPVOID p)
{
    Reader *r = (Reader *)p;
    r->bad = ~0ull;
    for (u64 i = 0; i < r->size; i++) {
        if (r->v[i] != r->ref[i]) {
            r->bad = i;
            break;
        }
    }
    return 0;
}

static void mapall_child(const char *path)
{
    u64 size;
    HANDLE h = open_ro(path), th[2];
    u64 n = file_size(h);
    u8 *ref = valloc(n + 1);
    for (u64 o = 0; o < n; o += 8 * MB) {
        pread(h, o, ref + o, (DWORD)(n - o < 8 * MB ? n - o : 8 * MB));
    }
    const u8 *v = map_ro(h, &size);
    Reader r[2] = {{v, ref, size, 0}, {v, ref, size, 0}};
    for (int i = 0; i < 2; i++) {
        if (!(th[i] = CreateThread(NULL, 0, reader, &r[i], 0, NULL))) {
            die("CreateThread error %u", GetLastError());
        }
    }

    if (WaitForMultipleObjects(2, th, TRUE, 300000) != WAIT_OBJECT_0) {
        die("readers did not end");
    }

    for (int i = 0; i < 2; i++) {
        if (r[i].bad != ~0ull) {
            die("child: view byte %U is %x, ReadFile gives %x", r[i].bad, v[r[i].bad],
                ref[r[i].bad]);
        }
    }
    say("child: 2 threads read all %U bytes of the view: equal to ReadFile ok", size);
    ExitProcess(0);
}

static void mapall_mode(const char *path)
{
    char exe[300], cmd[700];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;

    if (!GetModuleFileNameA(NULL, exe, sizeof exe)) {
        die("GetModuleFileNameA error %u", GetLastError());
    }

    sfmt(cmd, sizeof cmd, "\"%s\" mapchild %s", exe, path);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;

    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        die("CreateProcessA error %u", GetLastError());
    }

    if (WaitForSingleObject(pi.hProcess, 600000) != WAIT_OBJECT_0) {
        die("the child did not end");
    }

    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (code) {
        die("the child exited with code %u", code);
    }

    say("child process read every byte of a view ok");
}

/* --------------------------------------------------------------- spawn */

static void spawn_mode(u64 n)
{
    char exe[300], *slash = NULL;
    u64 t[64];

    if (!n || n > 64) {
        die("spawn: 1 to 64 processes");
    }

    if (!GetModuleFileNameA(NULL, exe, sizeof exe)) {
        die("GetModuleFileNameA error %u", GetLastError());
    }

    for (char *c = exe; *c; c++) {
        if (*c == '\\') {
            slash = c;
        }
    }

    if (!slash) {
        die("no directory in %s", exe);
    }

    lstrcpyA(slash + 1, "hello.exe");
    for (u64 i = 0; i < n; i++) {
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        u64 t0 = now_us();

        if (!CreateProcessA(exe, NULL, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            die("CreateProcessA(%s) error %u", exe, GetLastError());
        }

        WaitForSingleObject(pi.hProcess, INFINITE);
        t[i] = now_us() - t0;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    for (u64 i = 1; i < n; i++) {
        for (u64 j = i; j > 0 && t[j - 1] > t[j]; j--) {
            u64 x = t[j];
            t[j] = t[j - 1];
            t[j - 1] = x;
        }
    }
    say("start and exit of hello.exe: median %U us of %U", t[n / 2], n);
}

void entry(void)
{
    int argc = get_args();
    u64 n;

    if (argc == 0) {
        commit_mode();
    } else if (argc == 2 && !lstrcmpA(g_argv[0], "map")) {
        map_mode(g_argv[1]);
    } else if (argc == 2 && !lstrcmpA(g_argv[0], "mapall")) {
        mapall_mode(g_argv[1]);
    } else if (argc == 2 && !lstrcmpA(g_argv[0], "mapchild")) {
        mapall_child(g_argv[1]);
    } else if (argc == 2 && !lstrcmpA(g_argv[0], "spawn") && parse_num(g_argv[1], 1, &n)) {
        spawn_mode(n);
    } else {
        die("usage: vmtest | map <file> | mapall <file> | spawn <n>");
    }

    pass();
}

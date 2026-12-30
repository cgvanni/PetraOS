/* limtest.c - the fixed tables of a program: more entries than a browser needs, and a failure
   with the documented error when a table is full.

       limtest            open files, file searches, mappings, views, GDI objects, device contexts,
   threads, memory regions limtest full       opens files until CreateFile fails, then reserves
   memory regions until VirtualAlloc fails (the kernel logs both; see "limits") limtest bench time
   of the calls that take an entry: files, GDI objects, messages, memory regions

   Prints "limtest: PASS" or "limtest: FAIL ...". */
#define TEST_NAME "limtest"
#include "ptest.h"

#define FILES        600   /* 256 was the size of the table before */
#define SEARCHES     40    /* 8 */
#define MAPS         150   /* 64, also for views */
#define OBJECTS      1500  /* 512 */
#define DCS          150   /* 64 */
#define THREADS      300   /* 128 with the first */
#define REGIONS      10000 /* 4096; the table grows now, up to 262144 */
#define MOST         4096
#define MOST_REGIONS 300000

static void *s_r[REGIONS];

static HANDLE s_h[MOST];

static HANDLE open_readme(void)
{
    return CreateFileA("C:\\PetraOS\\system\\readme.txt", GENERIC_READ, FILE_SHARE_READ, NULL,
                       OPEN_EXISTING, 0, NULL);
}

static HANDLE s_go;
static volatile LONG s_ran;

static DWORD WINAPI waiter(void *arg)
{
    (void)arg;
    InterlockedIncrement(&s_ran);
    WaitForSingleObject(s_go, INFINITE);
    return 0;
}

/* THREADS threads that live at the same time. */
static void threads(void)
{
    int i;
    s_go = CreateEventA(NULL, TRUE, FALSE, NULL);
    for (i = 0; i < THREADS; i++) {
        if (!(s_h[i] = CreateThread(NULL, 65536, waiter, NULL, 0, NULL))) {
            die("CreateThread number %d: error %u", i + 1, GetLastError());
        }
    }
    for (i = 0; i < 3000 && s_ran < THREADS; i++) {
        Sleep(10);
    }

    if (s_ran != THREADS) {
        die("%d of %d threads ran", (int)s_ran, THREADS);
    }

    SetEvent(s_go);
    for (i = 0; i < THREADS; i++) {
        if (WaitForSingleObject(s_h[i], 30000) != WAIT_OBJECT_0) {
            die("thread number %d did not end", i + 1);
        }

        CloseHandle(s_h[i]);
    }
    CloseHandle(s_go);
    say("%d threads at the same time ok", THREADS);
}

/* REGIONS reservations at the same time. One page of every 100th is used. Every second one is
   released first, which moves the entries behind it in the kernel's table; the others must
   still be what they were. */
static void regions(void)
{
    MEMORY_BASIC_INFORMATION mi;
    int i;
    for (i = 0; i < REGIONS; i++) {
        if (!(s_r[i] = VirtualAlloc(NULL, 65536, MEM_RESERVE, PAGE_READWRITE))) {
            die("VirtualAlloc number %d: error %u", i + 1, GetLastError());
        }
    }
    for (i = 0; i < REGIONS; i += 100) {
        int *p = (int *)VirtualAlloc(s_r[i], 4096, MEM_COMMIT, PAGE_READWRITE);
        if (!p) {
            die("commit in region number %d: error %u", i + 1, GetLastError());
        }

        *p = i;
    }
    for (i = 1; i < REGIONS; i += 2) {
        if (!VirtualFree(s_r[i], 0, MEM_RELEASE)) {
            die("VirtualFree of region number %d: error %u", i + 1, GetLastError());
        }
    }
    for (i = 0; i < REGIONS; i += 2) {
        if (!VirtualQuery((char *)s_r[i] + 4096, &mi, sizeof mi) || mi.AllocationBase != s_r[i] ||
            mi.AllocationProtect != PAGE_READWRITE) {
            die("VirtualQuery in region number %d", i + 1);
        }

        if (i % 100 == 0 && *(int *)s_r[i] != i) {
            die("region number %d has the wrong content", i + 1);
        }

        if (!VirtualFree(s_r[i], 0, MEM_RELEASE)) {
            die("VirtualFree of region number %d: error %u", i + 1, GetLastError());
        }
    }
    say("%d memory regions ok", REGIONS);
}

/* Reservations of 64 KB until VirtualAlloc fails: the table of regions has reached its largest
 * size. */
static void regions_until_full(void)
{
    void **r = (void **)VirtualAlloc(NULL, MOST_REGIONS * sizeof(void *), MEM_COMMIT | MEM_RESERVE,
                                     PAGE_READWRITE);
    void *one;
    int n = 0;
    DWORD err;

    if (!r) {
        die("VirtualAlloc of the list: error %u", GetLastError());
    }

    while (n < MOST_REGIONS &&
           (r[n] = VirtualAlloc(NULL, 65536, MEM_RESERVE, PAGE_NOACCESS)) != NULL) {
        n++;
    }
    err = GetLastError();

    if (n == MOST_REGIONS) {
        die("%d regions are reserved and VirtualAlloc still succeeds", n);
    }

    if (err != ERROR_NOT_ENOUGH_MEMORY) {
        die("VirtualAlloc fails with error %u at region %d, expected %u", err, n,
            ERROR_NOT_ENOUGH_MEMORY);
    }

    for (int i = n; i-- > 0;) {
        if (!VirtualFree(r[i], 0, MEM_RELEASE)) {
            die("VirtualFree of region number %d: error %u", i + 1, GetLastError());
        }
    }

    if (!(one = VirtualAlloc(NULL, 65536, MEM_RESERVE, PAGE_NOACCESS))) {
        die("VirtualAlloc fails after all regions were released");
    }

    VirtualFree(one, 0, MEM_RELEASE);
    VirtualFree(r, 0, MEM_RELEASE);
    say("the table was full after %d reservations of memory regions (error %u), and usable after "
        "they were released ok",
        n, err);
}

static void until_full(void)
{
    int n = 0;
    DWORD err;
    while (n < MOST && (s_h[n] = open_readme()) != INVALID_HANDLE_VALUE) {
        n++;
    }
    err = GetLastError();

    if (n == MOST) {
        die("%d files are open and CreateFile still succeeds", n);
    }

    if (err != ERROR_TOO_MANY_OPEN_FILES) {
        die("CreateFile fails with error %u at file %d, expected %u", err, n,
            ERROR_TOO_MANY_OPEN_FILES);
    }

    for (int i = 0; i < n; i++) {
        CloseHandle(s_h[i]);
    }

    if ((s_h[0] = open_readme()) == INVALID_HANDLE_VALUE) {
        die("CreateFile fails after all files were closed");
    }

    CloseHandle(s_h[0]);
    say("the table was full at %d open files (error %u), and usable after they were closed ok", n,
        err);
}

/* 200 entries at a time, so that it also runs with the table sizes of before. */
static void bench(void)
{
    MSG m;
    u64 t0 = now_us(), t1, t2, t3;
    for (int r = 0; r < 50; r++) {
        for (int i = 0; i < 200; i++) {
            s_h[i] = open_readme();
        }
        for (int i = 0; i < 200; i++) {
            CloseHandle(s_h[i]);
        }
    }
    t1 = now_us();
    for (int r = 0; r < 50; r++) {
        for (int i = 0; i < 200; i++) {
            s_h[i] = (HANDLE)CreateSolidBrush((COLORREF)i);
        }
        for (int i = 0; i < 200; i++) {
            DeleteObject((HGDIOBJ)s_h[i]);
        }
    }
    t2 = now_us();
    for (int i = 0; i < 100000; i++) {
        PostThreadMessageW(GetCurrentThreadId(), WM_USER, (WPARAM)i, 0);

        if (!PeekMessageW(&m, NULL, 0, 0, PM_REMOVE) || m.wParam != (WPARAM)i) {
            die("message %d did not come back", i);
        }
    }
    t3 = now_us();
    say("bench: CreateFile+CloseHandle %u ns, CreateSolidBrush+DeleteObject %u ns, "
        "PostThreadMessage+PeekMessage %u ns",
        (unsigned)((t1 - t0) * 1000 / 10000), (unsigned)((t2 - t1) * 1000 / 10000),
        (unsigned)((t3 - t2) * 1000 / 100000));
    {
        DWORD old;

        char *page = (char *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!page) {
            die("VirtualAlloc of one page: error %u", GetLastError());
        }

        page[0] = 1;
        t0 = now_us();
        for (int i = 0; i < 50000; i++) {
            if (!VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old) ||
                !VirtualProtect(page, 4096, PAGE_READWRITE, &old)) {
                die("VirtualProtect, round %d: error %u", i, GetLastError());
            }
        }
        t1 = now_us();
        say("bench: VirtualProtect to read+execute and back %u ns",
            (unsigned)((t1 - t0) * 1000 / 50000));
        VirtualFree(page, 0, MEM_RELEASE);
        t0 = now_us();
        for (int r = 0; r < 50; r++) {
            for (int i = 0; i < 200; i++) {
                s_h[i] = (HANDLE)VirtualAlloc(NULL, 65536, MEM_RESERVE, PAGE_READWRITE);
            }
            for (int i = 0; i < 200; i++) {
                VirtualFree(s_h[i], 0, MEM_RELEASE);
            }
        }
        t1 = now_us();
        say("bench: VirtualAlloc+VirtualFree of a reservation %u ns",
            (unsigned)((t1 - t0) * 1000 / 10000));
    }
}

void entry(void)
{
    WIN32_FIND_DATAA fd;
    char buf[8];
    DWORD got;
    int i;

    if (get_args() >= 1 && g_argv[0][0] == 'f') {
        until_full();
        regions_until_full();
        pass();
    }

    if (get_args() >= 1 && g_argv[0][0] == 'b') {
        bench();
        pass();
    }

    for (i = 0; i < FILES; i++) {
        if ((s_h[i] = open_readme()) == INVALID_HANDLE_VALUE) {
            die("CreateFile number %d: error %u", i + 1, GetLastError());
        }
    }

    if (!ReadFile(s_h[FILES - 1], buf, 4, &got, NULL) || got != 4) {
        die("ReadFile from file number %d", FILES);
    }

    for (i = 0; i < FILES; i++) {
        if (!CloseHandle(s_h[i])) {
            die("CloseHandle of file number %d", i + 1);
        }
    }
    say("%d open files ok", FILES);

    for (i = 0; i < SEARCHES; i++) {
        if ((s_h[i] = FindFirstFileA("C:\\PetraOS\\system\\*", &fd)) == INVALID_HANDLE_VALUE) {
            die("FindFirstFile number %d: error %u", i + 1, GetLastError());
        }
    }
    for (i = 0; i < SEARCHES; i++) {
        if (!FindClose(s_h[i])) {
            die("FindClose number %d", i + 1);
        }
    }
    say("%d file searches ok", SEARCHES);

    for (i = 0; i < MAPS; i++) {
        void *v;

        if (!(s_h[i] =
                  CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 65536, NULL))) {
            die("CreateFileMapping number %d: error %u", i + 1, GetLastError());
        }

        if (!(v = MapViewOfFile(s_h[i], FILE_MAP_WRITE, 0, 0, 0))) {
            die("MapViewOfFile number %d: error %u", i + 1, GetLastError());
        }

        *(int *)v = i;
        s_h[MAPS + i] = (HANDLE)v;
    }
    for (i = 0; i < MAPS; i++) {
        if (*(int *)s_h[MAPS + i] != i) {
            die("view number %d has the wrong content", i + 1);
        }

        if (!UnmapViewOfFile((void *)s_h[MAPS + i]) || !CloseHandle(s_h[i])) {
            die("unmap or close of mapping number %d", i + 1);
        }
    }
    say("%d file mappings with a view each ok", MAPS);

    for (i = 0; i < OBJECTS; i++) {
        if (!(s_h[i] = (HANDLE)CreateSolidBrush((COLORREF)i))) {
            die("CreateSolidBrush number %d: error %u", i + 1, GetLastError());
        }
    }
    for (i = 0; i < OBJECTS; i++) {
        if (!DeleteObject((HGDIOBJ)s_h[i])) {
            die("DeleteObject number %d", i + 1);
        }
    }
    say("%d GDI objects ok", OBJECTS);

    for (i = 0; i < DCS; i++) {
        if (!(s_h[i] = (HANDLE)CreateCompatibleDC(NULL))) {
            die("CreateCompatibleDC number %d: error %u", i + 1, GetLastError());
        }
    }
    for (i = 0; i < DCS; i++) {
        if (!DeleteDC((HDC)s_h[i])) {
            die("DeleteDC number %d", i + 1);
        }
    }
    say("%d device contexts ok", DCS);
    threads();
    regions();
    pass();
}

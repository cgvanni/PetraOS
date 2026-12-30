/* readtest.c - read part of a file and print the CRC-32 of the bytes read,
   so that tests/suite/test.py can compare it with the value it computes from the
   disk image it built.

       readtest <file> <offset> <length> <chunk>[+<align>]
           ReadFile calls of <chunk> bytes (the last one shorter) into a
           buffer that starts <align> bytes after a page boundary.
       readtest -map <file> <offset> <length>
           MapViewOfFile of <length> bytes at <offset> (a multiple of 64 KB).

   Output: readtest: <n> bytes at <offset>: crc32 <8 hex digits>
           readtest: <MB> MB in <ms> ms, <x.xx> MB/s     (ReadFile time only; with
                     -map MapViewOfFile and reading the view, CRC included)
   A read that ends at the end of the file returns fewer bytes; <n> is the
   number of bytes the calls returned. */
#define TEST_NAME "readtest"
#include "ptest.h"

static u32 g_crc_tab[256];

static void crc_init(void)
{
    for (u32 i = 0; i < 256; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        g_crc_tab[i] = c;
    }
}

static u32 crc_add(u32 crc, const u8 *p, u64 n)
{
    crc = ~crc;
    while (n--) {
        crc = g_crc_tab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

static u64 num(const char *s)
{
    u64 v;

    if (!parse_num(s, 1, &v)) {
        die("bad number '%s'", s);
    }

    return v;
}

static void report(u64 off, u64 got, u32 crc, u64 us)
{
    say("%U bytes at %U: crc32 %x", got, off, crc);

    if (!us) {
        us = 1;
    }

    say("%U MB in %U ms, %F MB/s", got >> 20, us / 1000, got * 100 / us * 1000000 / (1024 * 1024));
}

static void map_mode(const char *path, u64 off, u64 len)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        die("CreateFileA(%s) error %u", path, GetLastError());
    }

    HANDLE m = CreateFileMappingA(h, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!m) {
        die("CreateFileMappingA error %u", GetLastError());
    }

    u64 t0 = now_us();

    const u8 *v =
        (const u8 *)MapViewOfFile(m, FILE_MAP_READ, (DWORD)(off >> 32), (DWORD)off, (SIZE_T)len);
    if (!v) {
        die("MapViewOfFile error %u", GetLastError());
    }

    u32 crc = crc_add(0, v, len); /* the view's pages are read here, on first use */
    report(off, len, crc, now_us() - t0);

    if (!UnmapViewOfFile(v)) {
        die("UnmapViewOfFile error %u", GetLastError());
    }

    CloseHandle(m);
    CloseHandle(h);
}

void entry(void)
{
    int argc = get_args();
    crc_init();

    if (argc == 4 && !lstrcmpA(g_argv[0], "-map")) {
        map_mode(g_argv[1], num(g_argv[2]), num(g_argv[3]));
        ExitProcess(0);
    }

    if (argc != 4) {
        die("usage: readtest <file> <offset> <length> <chunk>[+<align>] | -map <file> <offset> "
            "<length>");
    }

    char *plus = g_argv[3];
    while (*plus && *plus != '+') {
        plus++;
    }
    u64 align = 0;

    if (*plus) {
        *plus = 0;
        align = num(plus + 1);
    }

    u64 off = num(g_argv[1]), len = num(g_argv[2]), chunk = num(g_argv[3]);

    if (!chunk || chunk > 0x7FFFFFFFull || align >= 4096) {
        die("bad chunk or align");
    }

    u8 *mem =
        (u8 *)VirtualAlloc(NULL, (SIZE_T)(chunk + 8192), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) {
        die("VirtualAlloc(%U) failed", chunk + 8192);
    }

    u8 *buf = mem + align;

    HANDLE h = CreateFileA(g_argv[0], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        die("CreateFileA(%s) error %u", g_argv[0], GetLastError());
    }

    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)off;

    if (!SetFilePointerEx(h, pos, NULL, FILE_BEGIN)) {
        die("SetFilePointerEx error %u", GetLastError());
    }

    u32 crc = 0;
    u64 got = 0, us = 0;
    while (got < len) {
        DWORD want = (DWORD)(len - got < chunk ? len - got : chunk), n = 0;
        buf[want] = 0xA5; /* the byte after the request must stay */
        u64 t0 = now_us();

        if (!ReadFile(h, buf, want, &n, NULL)) {
            die("ReadFile at %U error %u", off + got, GetLastError());
        }

        us += now_us() - t0;

        if (n > want || buf[want] != 0xA5) {
            die("ReadFile at %U wrote past the request", off + got);
        }

        crc = crc_add(crc, buf, n);
        got += n;

        if (n < want) {
            break; /* end of the file */
        }
    }
    CloseHandle(h);
    report(off, got, crc, us);
    ExitProcess(0);
}

/* maptest.c - file mappings, the way programs that load large data files
   (model weights, for one) use them: CreateFileMapping + MapViewOfFile.

       maptest <file> [MB]      default 8 MB; the file is created and deleted

   Checks: a read-only view of the whole file, a view of a part of it, a view
   that outlives its handles, and a writable view whose changes reach the
   file. Prints "maptest: PASS" or "maptest: FAIL ...". */
#define TEST_NAME "maptest"
#include "ptest.h"

#define MB (1u << 20)

static u8 pat(u64 i) { return (u8)(((u32)i * 0x9E3779B1u) >> 24 ^ (u32)(i >> 16)); }

/* First offset in [pos, pos+n) where p[] differs from the pattern, or ~0. */
static u64 check(const u8 *p, u64 pos, u64 n)
{
    for (u64 i = 0; i < n; i++) {
        if (p[i] != pat(pos + i)) {
            return pos + i;
        }
    }
    return ~0ull;
}

static HANDLE open_(const char *p, DWORD access, DWORD disp)
{
    HANDLE h = CreateFileA(p, access, FILE_SHARE_READ, NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        die("CreateFileA(%s) error %u", p, GetLastError());
    }

    return h;
}

void entry(void)
{
    u64 mb = 8, size, bad, t0, t1;
    HANDLE h, m;
    u8 *buf, *v, *part;
    DWORD n;
    int argc = get_args();
    const char *path = g_argv[0];

    if (argc < 1 || (argc > 1 && (!parse_num(g_argv[1], 1, &mb) || !mb))) {
        die("usage: maptest <file> [MB]");
    }

    size = mb * MB + 12345; /* not a multiple of anything */

    /* the file */
    buf = (u8 *)VirtualAlloc(NULL, MB, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) {
        die("VirtualAlloc failed");
    }

    h = open_(path, GENERIC_WRITE, CREATE_ALWAYS);
    for (u64 pos = 0; pos < size; pos += MB) {
        DWORD k = (DWORD)(size - pos < MB ? size - pos : MB);
        for (DWORD i = 0; i < k; i++) {
            buf[i] = pat(pos + i);
        }

        if (!WriteFile(h, buf, k, &n, NULL) || n != k) {
            die("WriteFile at %U: error %u", pos, GetLastError());
        }
    }
    CloseHandle(h);

    /* read-only view of everything */
    h = open_(path, GENERIC_READ, OPEN_EXISTING);

    m = CreateFileMappingA(h, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!m) {
        die("CreateFileMappingA error %u", GetLastError());
    }

    t0 = now_us();

    v = (u8 *)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    if (!v) {
        die("MapViewOfFile error %u", GetLastError());
    }

    if ((bad = check(v, 0, size)) != ~0ull) {
        die("whole view: wrong byte at offset %U", bad);
    }

    t1 = now_us();
    say("%U MB mapped and verified in %U ms", mb, (t1 - t0) / 1000);

    /* a part: offset 3 * 64 KB, 100000 bytes */
    part = (u8 *)MapViewOfFile(m, FILE_MAP_READ, 0, 3 * 65536, 100000);
    if (!part) {
        die("MapViewOfFile(offset) error %u", GetLastError());
    }

    if ((bad = check(part, 3 * 65536, 100000)) != ~0ull) {
        die("partial view: wrong byte at offset %U", bad);
    }

    if (!UnmapViewOfFile(part)) {
        die("UnmapViewOfFile error %u", GetLastError());
    }

    say("view of a part of the file ok");

    /* the view outlives the handles */
    CloseHandle(m);
    CloseHandle(h);

    if ((bad = check(v + size - 70000, size - 70000, 70000)) != ~0ull) {
        die("after CloseHandle: wrong byte at offset %U", bad);
    }

    if (!UnmapViewOfFile(v)) {
        die("UnmapViewOfFile error %u", GetLastError());
    }

    if (UnmapViewOfFile(v)) {
        die("UnmapViewOfFile succeeded twice");
    }

    say("view stays valid after its handles are closed ok");

    /* writable view: the changes must be in the file afterwards */
    h = open_(path, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);

    m = CreateFileMappingA(h, NULL, PAGE_READWRITE, 0, 0, NULL);
    if (!m) {
        die("CreateFileMappingA(PAGE_READWRITE) error %u", GetLastError());
    }

    v = (u8 *)MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0);
    if (!v) {
        die("MapViewOfFile(FILE_MAP_WRITE) error %u", GetLastError());
    }

    for (u64 pos = 777; pos < size; pos += 300007) {
        v[pos] = (u8)~pat(pos);
    }
    v[size - 1] = (u8)~pat(size - 1);

    if (!FlushViewOfFile(v, 0)) {
        die("FlushViewOfFile error %u", GetLastError());
    }

    if (!UnmapViewOfFile(v)) {
        die("UnmapViewOfFile error %u", GetLastError());
    }

    CloseHandle(m);
    CloseHandle(h);

    h = open_(path, GENERIC_READ, OPEN_EXISTING);
    for (u64 pos = 0; pos < size; pos += MB) {
        DWORD k = (DWORD)(size - pos < MB ? size - pos : MB);
        if (!ReadFile(h, buf, k, &n, NULL) || n != k) {
            die("ReadFile at %U: error %u", pos, GetLastError());
        }

        for (DWORD i = 0; i < k; i++) {
            u64 o = pos + i;

            int changed = (o >= 777 && (o - 777) % 300007 == 0) || o == size - 1;
            if (buf[i] != (u8)(changed ? ~pat(o) : pat(o))) {
                die("after the writable view: wrong byte at offset %U", o);
            }
        }
    }
    CloseHandle(h);
    say("changes made through a writable view are in the file ok");

    if (!DeleteFileA(path)) {
        die("DeleteFileA error %u", GetLastError());
    }

    pass();
}

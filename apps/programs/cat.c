/* cat.c - print a file: CreateFileA/GetFileSize/ReadFile/CloseHandle, GetLastError on failure. */
#include "mini.h"

void entry(void)
{
    const char *p = GetCommandLineA();
    char name[MAX_PATH];
    HANDLE h, heap = GetProcessHeap();
    DWORD size, got, total = 0;
    char *buf;

    next_arg(&p, name, sizeof(name));               /* skip argv[0] */
    if (!next_arg(&p, name, sizeof(name))) {
        out("usage: cat <file>\r\n");
        ExitProcess(2);
    }
    h = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        outf("cat: cannot open %s (error %lu)\r\n", name, GetLastError());
        ExitProcess(1);
    }
    size = GetFileSize(h, NULL);
    if (size == INVALID_FILE_SIZE) {
        outf("cat: GetFileSize failed (error %lu)\r\n", GetLastError());
        CloseHandle(h);
        ExitProcess(1);
    }
    buf = (char *)HeapAlloc(heap, 0, size ? size : 1);
    if (!buf) {
        out("cat: out of memory\r\n");
        ExitProcess(1);
    }
    while (total < size) {
        if (!ReadFile(h, buf + total, size - total, &got, NULL)) {
            outf("cat: ReadFile failed (error %lu)\r\n", GetLastError());
            ExitProcess(1);
        }
        if (got == 0) break;                        /* unexpected EOF */
        total += got;
    }
    CloseHandle(h);
    outn(buf, total);
    HeapFree(heap, 0, buf);
    ExitProcess(0);
}

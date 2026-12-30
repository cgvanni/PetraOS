/* dir.c - list files with FindFirstFileA/FindNextFileA/FindClose: name and size. */
#include "mini.h"

void entry(void)
{
    const char *p = GetCommandLineA();
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    DWORD files = 0, dirs = 0, bytes = 0;

    next_arg(&p, pattern, sizeof(pattern)); /* skip argv[0] */

    if (!next_arg(&p, pattern, sizeof(pattern))) {
        pattern[0] = '*';
        pattern[1] = 0;
    }

    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        outf("dir: no files match %s (error %lu)\r\n", pattern, GetLastError());
        ExitProcess(1);
    }

    do {
        if (lstrcmpA(fd.cFileName, ".") == 0 || lstrcmpA(fd.cFileName, "..") == 0) {
            continue;
        }

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            outf("%-12s      <DIR>\r\n", fd.cFileName);
            dirs++;
        } else {
            outf("%-12s %10lu\r\n", fd.cFileName, fd.nFileSizeLow);
            files++;
            bytes += fd.nFileSizeLow;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    outf("%lu file(s), %lu bytes, %lu dir(s)\r\n", files, bytes, dirs);
    ExitProcess(0);
}

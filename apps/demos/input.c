/* input.c - read a line from stdin with ReadFile, strip CR/LF, greet. */
#include "mini.h"

void entry(void)
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    char name[128];
    DWORD got, n = 0;
    int i;

    out("What is your name? ");
    /* a console ReadFile returns a whole line; a pipe may return pieces */
    while (n < sizeof(name) - 1) {
        if (!ReadFile(in, name + n, (DWORD)(sizeof(name) - 1 - n), &got, NULL) || got == 0) {
            break;
        }

        n += got;

        if (name[n - 1] == '\n') {
            break;
        }
    }
    name[n] = 0;
    for (i = 0; name[i]; i++) {
        if (name[i] == '\r' || name[i] == '\n') {
            name[i] = 0;
            break;
        }
    }

    /* a console echoes the typed Enter; when stdin is a pipe/file, end the prompt line */
    if (GetFileType(in) != FILE_TYPE_CHAR) {
        out("\r\n");
    }

    outf("Hello, %s!\r\n", name[0] ? name : "stranger");
    ExitProcess(0);
}

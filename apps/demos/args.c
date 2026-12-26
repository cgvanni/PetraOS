/* args.c - GetCommandLineA and MS-style argument parsing; exit code = argc (incl. argv[0]). */
#include "mini.h"

void entry(void)
{
    const char *cl = GetCommandLineA();
    const char *p = cl;
    char arg[512];
    int argc = 0;

    outf("cmdline: [%s]\r\n", cl);
    while (next_arg(&p, arg, sizeof(arg))) {
        outf("argv[%d] = [%s]\r\n", argc, arg);
        argc++;
    }
    outf("argc = %d\r\n", argc);
    ExitProcess((UINT)argc);
}

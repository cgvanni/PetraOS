/* fixed.c - hello linked /FIXED /BASE:0x140000000 (no relocations): loader's preferred-base path. */
#include "mini.h"

void entry(void)
{
    ULONG_PTR base = (ULONG_PTR)GetModuleHandleA(NULL);
    char buf[64];
    out("Hello from fixed.exe (no relocations)\r\n");
    /* wsprintfA has no 64-bit integer format: print the two halves */
    outn(buf, (DWORD)wsprintfA(buf, "module base = 0x%08lX%08lX\r\n",
                               (DWORD)(base >> 32), (DWORD)base));
    ExitProcess(base == 0x140000000ull ? 0 : 1);
}

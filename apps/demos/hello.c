/* hello.c - minimal PE: GetStdHandle + WriteFile + ExitProcess(0). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void entry(void)
{
    static const char msg[] = "Hello, world!\r\n";
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), msg, sizeof(msg) - 1, &written, NULL);
    ExitProcess(0);
}

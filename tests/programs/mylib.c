/* mylib.c - test DLL: exports add/greeting/greetlen/attached; DllMain + its own kernel32 imports. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static int g_attached;            /* uninitialised data: must be zero at load */
static char g_greeting[64];

/* An initialised absolute pointer: gives the DLL a base relocation (DIR64)
   that must be applied whenever it is not loaded at 0x180000000. */
const char *mylib_text = "Hello from mylib.dll!";

/* Runs on DLL_PROCESS_ATTACH when loaded as a static import.  The greeting
   is built here with an imported function, so greeting() only returns the
   text if DllMain ran, the DLL's own imports were bound and it was relocated. */
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_attached++;
        lstrcpyA(g_greeting, mylib_text);
    }
    return TRUE;
}

__declspec(dllexport) int add(int a, int b)
{
    return a + b;
}

__declspec(dllexport) const char *greeting(void)
{
    return g_greeting;
}

__declspec(dllexport) int greetlen(void)
{
    return lstrlenA(g_greeting);
}

__declspec(dllexport) int attached(void)
{
    return g_attached;
}

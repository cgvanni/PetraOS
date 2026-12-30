/* petra_crt0_winmain.c -- GUI entry point calling WinMain(). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern void petra_crt_startup_init(int app_type);
extern char *__cdecl _get_narrow_winmain_command_line(void);
extern void __cdecl exit(int code);
extern int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine,
                          int nCmdShow);

void __cdecl petra_WinMainCRTStartup(void)
{
    petra_crt_startup_init(2 /* gui */);
    int ret =
        WinMain(GetModuleHandleA(NULL), NULL, _get_narrow_winmain_command_line(), SW_SHOWDEFAULT);
    exit(ret);
}

/* petra_crt0_main.c -- Clean-room console entry point calling main(argc, argv, envp). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern void petra_crt_startup_init(int app_type);
extern int  *__cdecl __p___argc(void);
extern char ***__cdecl __p___argv(void);
extern char ***__cdecl __p__environ(void);
extern void __cdecl exit(int code);
extern int  __cdecl main(int argc, char **argv, char **envp);

void __cdecl petra_mainCRTStartup(void)
{
    petra_crt_startup_init(1 /* console */);
    int ret = main(*__p___argc(), *__p___argv(), *__p__environ());
    exit(ret);
}

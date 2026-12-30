/* wow64dll.c -- 32-bit test DLL for PetraOS WoW64 verification.
 * Exercises DllMain (process/thread attach), relocatable pointers,
 * __stdcall / __cdecl exports, and PE32 static __declspec(thread) TLS.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#pragma warning(disable : 4100)

int _fltused = 1;

static volatile LONG g_proc_attach = 0;
static volatile LONG g_thread_attach = 0;
static HINSTANCE g_hinst = NULL;

/* Relocatable pointer in .data -> verifies PE32 IMAGE_REL_BASED_HIGHLOW relocations */
static const char g_msg_buf[] = "wow64-reloc-ok";
static const char *g_reloc_ptr = g_msg_buf;

/* PE32 static TLS directory & variable */
#pragma section(".tls", long, read, write)
#pragma section(".tls$ZZZ", long, read, write)
#pragma section(".rdata$T", long, read)
#pragma comment(linker, "/INCLUDE:__tls_used")

__declspec(allocate(".tls")) char _tls_start = 0;
__declspec(allocate(".tls$ZZZ")) char _tls_end = 0;
ULONG _tls_index = 0;

__declspec(allocate(".rdata$T"))
const IMAGE_TLS_DIRECTORY32 _tls_used = {(ULONG)(ULONG_PTR)&_tls_start,
                                         (ULONG)(ULONG_PTR)&_tls_end,
                                         (ULONG)(ULONG_PTR)&_tls_index,
                                         0,
                                         0,
                                         0};

__declspec(thread) DWORD g_tls_val = 0x12345678u;

#pragma comment(linker, "/export:wow64_dll_add=_wow64_dll_add@8")
#pragma comment(linker, "/export:wow64_dll_mul=_wow64_dll_mul")
#pragma comment(linker, "/export:wow64_dll_proc_attaches=_wow64_dll_proc_attaches@0")
#pragma comment(linker, "/export:wow64_dll_thread_attaches=_wow64_dll_thread_attaches@0")
#pragma comment(linker, "/export:wow64_dll_reloc_str=_wow64_dll_reloc_str@0")
#pragma comment(linker, "/export:wow64_dll_tls_get=_wow64_dll_tls_get@0")
#pragma comment(linker, "/export:wow64_dll_tls_set=_wow64_dll_tls_set@4")
#pragma comment(linker, "/export:wow64_dll_base=_wow64_dll_base@0")

int __stdcall wow64_dll_add(int a, int b) { return a + b; }

int __cdecl wow64_dll_mul(int a, int b) { return a * b; }

LONG __stdcall wow64_dll_proc_attaches(void) { return g_proc_attach; }

LONG __stdcall wow64_dll_thread_attaches(void) { return g_thread_attach; }

const char *__stdcall wow64_dll_reloc_str(void) { return g_reloc_ptr; }

DWORD __stdcall wow64_dll_tls_get(void) { return g_tls_val; }

void __stdcall wow64_dll_tls_set(DWORD v) { g_tls_val = v; }

DWORD __stdcall wow64_dll_base(void) { return (DWORD)(ULONG_PTR)g_hinst; }

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;

    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = hinst;
        InterlockedIncrement(&g_proc_attach);
    } else if (reason == DLL_THREAD_ATTACH) {
        InterlockedIncrement(&g_thread_attach);
    }

    return TRUE;
}

/* vcruntime32.c -- Independently written 32-bit SysWOW64 vcruntime140.dll support.
 *
 * Paired with user/ucrt/vcruntime_mem.c and user/wow64/crt32_helpers.c.
 * Provides DllMain, 32-bit setjmp/longjmp, purecall, and minimal SEH/C++ EH
 * exports needed by 32-bit ucrtbase.dll, msvcrt.dll, and C/C++ programs.
 */
#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;
#include <ntstatus.h>
#include <stdint.h>
#include <stddef.h>

#pragma warning(disable: 4100 4273)

int _fltused = 1;

typedef void (__cdecl *purecall_handler_t)(void);
static purecall_handler_t g_purecall_handler = NULL;

purecall_handler_t __cdecl _set_purecall_handler(purecall_handler_t fn)
{
    purecall_handler_t old = g_purecall_handler;
    g_purecall_handler = fn;
    return old;
}

int __cdecl _purecall(void)
{
    if (g_purecall_handler) g_purecall_handler();
    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
    return 0;
}

void __cdecl __std_terminate(void)
{
    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
}

#define VCR_CXX_EXCEPTION_CODE 0xE06D7363u

/* x86 _JUMP_BUFFER register slot offsets (<setjmp.h>) */
#define JB32_OFF_EBP  0
#define JB32_OFF_EBX  4
#define JB32_OFF_EDI  8
#define JB32_OFF_ESI  12
#define JB32_OFF_ESP  16
#define JB32_OFF_EIP  20

/* 32-bit setjmp / longjmp (saves EBP, EBX, EDI, ESI, ESP, EIP in _JUMP_BUFFER) */
__declspec(naked) int __cdecl vcr32_setjmp(void *buf)
{
    __asm {
        mov  edx, [esp + 4]
        mov  [edx + JB32_OFF_EBP], ebp
        mov  [edx + JB32_OFF_EBX], ebx
        mov  [edx + JB32_OFF_EDI], edi
        mov  [edx + JB32_OFF_ESI], esi
        lea  eax, [esp + 4]
        mov  [edx + JB32_OFF_ESP], eax
        mov  eax, [esp]
        mov  [edx + JB32_OFF_EIP], eax
        xor  eax, eax
        ret
    }
}

__declspec(naked) void __cdecl vcr32_longjmp(void *buf, int val)
{
    __asm {
        mov  edx, [esp + 4]
        mov  eax, [esp + 8]
        test eax, eax
        jnz  lj_nz
        mov  eax, 1
    lj_nz:
        mov  ebp, [edx + JB32_OFF_EBP]
        mov  ebx, [edx + JB32_OFF_EBX]
        mov  edi, [edx + JB32_OFF_EDI]
        mov  esi, [edx + JB32_OFF_ESI]
        mov  esp, [edx + JB32_OFF_ESP]
        jmp  dword ptr [edx + JB32_OFF_EIP]
    }
}

/* Minimal SEH / C++ EH / RTTI stubs for 32-bit compatibility */
int __cdecl _except_handler3(void *rec, void *frame, void *ctx, void *disp)
{
    (void)rec; (void)frame; (void)ctx; (void)disp;
    return 1; /* ExceptionContinueSearch */
}

int __cdecl _except_handler4_common(void *cookie, void *check, void *rec, void *frame, void *ctx, void *disp)
{
    (void)cookie; (void)check; (void)rec; (void)frame; (void)ctx; (void)disp;
    return 1;
}

int __cdecl __C_specific_handler(void *rec, void *frame, void *ctx, void *disp)
{
    (void)rec; (void)frame; (void)ctx; (void)disp;
    return 1;
}

int __cdecl __CxxFrameHandler3(void *rec, void *frame, void *ctx, void *disp)
{
    (void)rec; (void)frame; (void)ctx; (void)disp;
    return 1;
}

int __cdecl __CxxFrameHandler4(void *rec, void *frame, void *ctx, void *disp)
{
    (void)rec; (void)frame; (void)ctx; (void)disp;
    return 1;
}

void __stdcall _CxxThrowException(void *obj, void *ti)
{
    (void)obj; (void)ti;
    TerminateProcess(GetCurrentProcess(), VCR_CXX_EXCEPTION_CODE);
}

void *__cdecl __RTDynamicCast(void *inptr, long vfdelta, void *srctype, void *dsttype, int isref)
{
    (void)vfdelta; (void)srctype; (void)dsttype; (void)isref;
    return inptr;
}

void *__cdecl __RTtypeid(void *inptr) { return inptr; }
void *__cdecl __RTCastToVoid(void *inptr) { return inptr; }

static void *g_cur_exc = NULL;
static void *g_cur_ctx = NULL;
void **__cdecl __current_exception(void) { return &g_cur_exc; }
void **__cdecl __current_exception_context(void) { return &g_cur_ctx; }
int    __cdecl __uncaught_exceptions(void) { return 0; }
int    __cdecl __uncaught_exception(void) { return 0; }

typedef struct _VCR32_STD_EXC {
    const char *what;
    unsigned char do_free;
} VCR32_STD_EXC;

void __cdecl __std_exception_copy(const VCR32_STD_EXC *from, VCR32_STD_EXC *to)
{
    if (!to) return;
    to->what = from ? from->what : NULL;
    to->do_free = 0;
}

void __cdecl __std_exception_destroy(VCR32_STD_EXC *data)
{
    if (data) { data->what = NULL; data->do_free = 0; }
}

int __cdecl __std_type_info_compare(const void *lhs, const void *rhs)
{
    return (lhs == rhs) ? 0 : ((lhs < rhs) ? -1 : 1);
}

void __cdecl __std_type_info_destroy_list(void *root) { (void)root; }
size_t __cdecl __std_type_info_hash(const void *td) { return (size_t)td; }
const char *__cdecl __std_type_info_name(const void *td, void *list)
{
    (void)list;
    return td ? (const char *)((const char *)td + 8) : "";
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst; (void)reason; (void)reserved;
    return TRUE;
}

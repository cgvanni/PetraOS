/* vcruntime32.c -- Independently written 32-bit SysWOW64 vcruntime140.dll support.
 *
 * Paired with user/ucrt/vcruntime_mem.c and user/wow64/crt32_helpers.c.
 * Provides DllMain, 32-bit setjmp/longjmp, per-thread EH data (PTD),
 * std::exception and std::type_info helpers, 32-bit MSVC RTTI
 * (__RTDynamicCast, __RTtypeid, __RTCastToVoid), and 32-bit MSVC C++
 * exception handling (_CxxThrowException, __CxxFrameHandler3).
 *
 * Known gaps:
 *   - __CxxFrameHandler4 returns ExceptionContinueSearch (MSVC x86 emits
 *     FH3 tables via __CxxFrameHandler3; FH4 is an x64/ARM64 format).
 *   - _except_handler3, _except_handler4_common, and __C_specific_handler
 *     return ExceptionContinueSearch (SEH __try/__except/__finally frame
 *     handlers are not implemented for 32-bit binaries).
 *   - __std_type_info_name returns the cached undecorated name when present
 *     or the decorated name directly without symbol demangling.
 *   - Hardware faults are not delivered into 32-bit SEH frames; synchronous
 *     C++ throw and explicit RaiseException are handled.
 */
#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;
#include <ntstatus.h>
#include <intrin.h>
#include <stdint.h>
#include <stddef.h>

#pragma warning(disable : 4100 4273 4733)

int _fltused = 1;

/* Helpers linked from user/ucrt/vcruntime_mem.c */
extern void *__cdecl memcpy(void *dst, const void *src, size_t n);
extern void *__cdecl memset(void *dst, int c, size_t n);
extern int vcr_strcmp(const char *a, const char *b);
extern size_t vcr_strlen(const char *s);

/* --------------------------------------------------- Constants & ABI structs */

#define VCR32_CXX_EXCEPTION_CODE 0xE06D7363u
#define VCR32_EH_MAGIC_NUMBER1   0x19930520u
#define VCR32_EH_MAGIC_NUMBER2   0x19930521u
#define VCR32_EH_MAGIC_NUMBER3   0x19930522u
#define VCR32_EH_PURE_MAGIC      0x19940000u

#define VCR32_EXCEPTION_UNWINDING 0x02u
#define VCR32_EXCEPTION_UNWIND    0x66u

/* Pointer-to-member displacement (x86 MSVC ABI) */
typedef struct _VCR32_PMD {
    int32_t mdisp; /* member displacement */
    int32_t pdisp; /* vbtable displacement (-1 if none) */
    int32_t vdisp; /* displacement inside vbtable */
} VCR32_PMD;

typedef char vcr32_pmd_size_check[sizeof(VCR32_PMD) == 12 ? 1 : -1];

/* MSVC x86 TypeDescriptor (direct pointers) */
typedef struct _VCR32_TYPE_DESCRIPTOR {
    const void *pVFTable;
    void *spare;
    char name[1];
} VCR32_TYPE_DESCRIPTOR;

/* CatchableType properties */
#define CT_IsSimpleType    0x00000001u
#define CT_ByReferenceOnly 0x00000002u
#define CT_HasVirtualBase  0x00000004u
#define CT_IsWinRTHandle   0x00000008u
#define CT_IsStdBadAlloc   0x00000010u

typedef struct _VCR32_CATCHABLE_TYPE {
    uint32_t properties;
    const VCR32_TYPE_DESCRIPTOR *pType;
    VCR32_PMD thisDisplacement;
    int32_t sizeOrOffset;
    void *copyFunction;
} VCR32_CATCHABLE_TYPE;

typedef char vcr32_ct_size_check[sizeof(VCR32_CATCHABLE_TYPE) == 28 ? 1 : -1];

typedef struct _VCR32_CATCHABLE_TYPE_ARRAY {
    int32_t nCatchableTypes;
    const VCR32_CATCHABLE_TYPE *arrayOfCatchableTypes[1];
} VCR32_CATCHABLE_TYPE_ARRAY;

/* ThrowInfo attributes */
#define TI_IsConst     0x01u
#define TI_IsVolatile  0x02u
#define TI_IsUnaligned 0x04u
#define TI_IsPure      0x08u
#define TI_IsWinRT     0x10u

typedef struct _VCR32_THROW_INFO {
    uint32_t attributes;
    void *pmfnUnwind;
    void *pForwardCompat;
    const VCR32_CATCHABLE_TYPE_ARRAY *pCatchableTypeArray;
} VCR32_THROW_INFO;

typedef char vcr32_ti_size_check[sizeof(VCR32_THROW_INFO) == 16 ? 1 : -1];

/* HandlerType adjectives */
#define HT_IsConst     0x00000001u
#define HT_IsVolatile  0x00000002u
#define HT_IsUnaligned 0x00000004u
#define HT_IsReference 0x00000008u
#define HT_IsResumable 0x00000010u
#define HT_IsStdDotDot 0x00000040u
#define HT_IsComplusEh 0x80000000u

/* MSVC x86 FH3 exception registration node on fs:[0] */
typedef struct _EH_REG_NODE32 {
    struct _EH_REG_NODE32 *next;
    void *handler;
    int32_t state;
} EH_REG_NODE32;

typedef char vcr32_rnode_size_check[sizeof(EH_REG_NODE32) == 12 ? 1 : -1];

/* MSVC x86 FH3 metadata tables (all direct 32-bit pointers) */
typedef struct _FH3_UNWIND_MAP_ENTRY32 {
    int32_t toState;
    void *action;
} FH3_UNWIND_MAP_ENTRY32;

typedef char vcr32_uw_size_check[sizeof(FH3_UNWIND_MAP_ENTRY32) == 8 ? 1 : -1];

typedef struct _FH3_HANDLER_TYPE32 {
    uint32_t adjectives;
    const VCR32_TYPE_DESCRIPTOR *pType;
    int32_t dispCatchObj;
    void *addressOfHandler;
} FH3_HANDLER_TYPE32;

typedef char vcr32_ht_size_check[sizeof(FH3_HANDLER_TYPE32) == 16 ? 1 : -1];

typedef struct _FH3_TRY_BLOCK32 {
    int32_t tryLow;
    int32_t tryHigh;
    int32_t catchHigh;
    int32_t nCatches;
    const FH3_HANDLER_TYPE32 *pHandlerArray;
} FH3_TRY_BLOCK32;

typedef char vcr32_tb_size_check[sizeof(FH3_TRY_BLOCK32) == 20 ? 1 : -1];

typedef struct _FH3_FUNC_INFO32 {
    uint32_t magicNumber;
    int32_t maxState;
    const FH3_UNWIND_MAP_ENTRY32 *pUnwindMap;
    uint32_t nTryBlocks;
    const FH3_TRY_BLOCK32 *pTryBlockMap;
    uint32_t nIPMapEntries;
    const void *pIPtoStateMap;
    const void *pESTypeList; /* valid if magic >= 0x19930521 */
    int32_t EHFlags;         /* valid if magic >= 0x19930522 */
} FH3_FUNC_INFO32;

typedef char vcr32_fi_size_check[sizeof(FH3_FUNC_INFO32) == 36 ? 1 : -1];

/* MSVC x86 RTTI descriptors (signature == 0, direct 32-bit pointers) */
struct _VCR32_RTTI_CLASS_HIERARCHY;

typedef struct _VCR32_RTTI_BASE_DESC {
    const VCR32_TYPE_DESCRIPTOR *pTypeDescriptor;
    uint32_t numContainedBases;
    VCR32_PMD where;
    uint32_t attributes;
    const struct _VCR32_RTTI_CLASS_HIERARCHY
        *pClassDescriptor; /* valid if attributes & BCD_HASPCHD */
} VCR32_RTTI_BASE_DESC;

typedef char vcr32_bcd_size_check[sizeof(VCR32_RTTI_BASE_DESC) == 28 ? 1 : -1];

#define BCD_NOTVISIBLE          0x01u
#define BCD_AMBIGUOUS           0x02u
#define BCD_PRIVORPROTBASE      0x04u
#define BCD_PRIVORPROTINCOMPOBJ 0x08u
#define BCD_VBOFCONTOBJ         0x10u
#define BCD_NONPOLYMORPHIC      0x20u
#define BCD_HASPCHD             0x40u

typedef struct _VCR32_RTTI_CLASS_HIERARCHY {
    uint32_t signature;
    uint32_t attributes; /* bit 0: multiple, bit 1: virtual */
    uint32_t numBaseClasses;
    const VCR32_RTTI_BASE_DESC *const *pBaseClassArray;
} VCR32_RTTI_CLASS_HIERARCHY;

typedef char vcr32_chd_size_check[sizeof(VCR32_RTTI_CLASS_HIERARCHY) == 16 ? 1 : -1];

typedef struct _VCR32_RTTI_COMPLETE_LOCATOR {
    uint32_t signature; /* 0 on x86 */
    uint32_t offset;
    uint32_t cdOffset;
    const VCR32_TYPE_DESCRIPTOR *pTypeDescriptor;
    const VCR32_RTTI_CLASS_HIERARCHY *pClassDescriptor;
} VCR32_RTTI_COMPLETE_LOCATOR;

typedef char vcr32_col_size_check[sizeof(VCR32_RTTI_COMPLETE_LOCATOR) == 20 ? 1 : -1];

/* Forward declarations */
void __stdcall _CxxThrowException(void *pExceptionObject, const VCR32_THROW_INFO *pThrowInfo);
void __cdecl __std_terminate(void);

/* --------------------------------------------------- Per-thread data (PTD) */

typedef struct _VCR32_CATCH_FRAME {
    struct _VCR32_CATCH_FRAME *prev;
    void *exc_obj;
    int rethrown;
} VCR32_CATCH_FRAME;

typedef struct _VCR32_PTD {
    struct _VCR32_PTD *free_next;
    PEXCEPTION_RECORD cur_exc;
    PCONTEXT cur_ctx;
    int uncaught_count;
    int processing_throw;
    void *se_translator;
    VCR32_CATCH_FRAME *catch_top;
} VCR32_PTD;

static DWORD g_vcr32_fls = FLS_OUT_OF_INDEXES;
static DWORD g_vcr32_tls = TLS_OUT_OF_INDEXES;
static SRWLOCK g_ptd32_lock = SRWLOCK_INIT;
static VCR32_PTD *g_ptd32_freelist = NULL;
static VCR32_PTD g_ptd32_fallback;

static VOID NTAPI vcr32_ptd_fls_cb(PVOID data)
{
    VCR32_PTD *p = (VCR32_PTD *)data;
    if (!p || p == &g_ptd32_fallback) {
        return;
    }

    AcquireSRWLockExclusive(&g_ptd32_lock);
    p->free_next = g_ptd32_freelist;
    g_ptd32_freelist = p;
    ReleaseSRWLockExclusive(&g_ptd32_lock);
}

static void vcr32_ensure_slot(void)
{
    if (g_vcr32_fls != FLS_OUT_OF_INDEXES || g_vcr32_tls != TLS_OUT_OF_INDEXES) {
        return;
    }

    AcquireSRWLockExclusive(&g_ptd32_lock);

    if (g_vcr32_fls == FLS_OUT_OF_INDEXES && g_vcr32_tls == TLS_OUT_OF_INDEXES) {
        g_vcr32_fls = FlsAlloc(vcr32_ptd_fls_cb);
        if (g_vcr32_fls == FLS_OUT_OF_INDEXES) {
            g_vcr32_tls = TlsAlloc();
        }
    }

    ReleaseSRWLockExclusive(&g_ptd32_lock);
}

static VCR32_PTD *vcr32_get_ptd(void)
{
    DWORD saved_err = GetLastError();
    vcr32_ensure_slot();

    VCR32_PTD *p = NULL;

    if (g_vcr32_fls != FLS_OUT_OF_INDEXES) {
        p = (VCR32_PTD *)FlsGetValue(g_vcr32_fls);
    } else if (g_vcr32_tls != TLS_OUT_OF_INDEXES) {
        p = (VCR32_PTD *)TlsGetValue(g_vcr32_tls);
    } else {
        SetLastError(saved_err);
        return &g_ptd32_fallback;
    }

    if (!p) {
        AcquireSRWLockExclusive(&g_ptd32_lock);

        if (g_ptd32_freelist) {
            p = g_ptd32_freelist;
            g_ptd32_freelist = p->free_next;
        }

        ReleaseSRWLockExclusive(&g_ptd32_lock);

        if (!p) {
            p = (VCR32_PTD *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(VCR32_PTD));
        } else {
            memset(p, 0, sizeof(VCR32_PTD));
        }

        if (p) {
            if (g_vcr32_fls != FLS_OUT_OF_INDEXES) {
                FlsSetValue(g_vcr32_fls, p);
            } else {
                TlsSetValue(g_vcr32_tls, p);
            }
        } else {
            p = &g_ptd32_fallback;
        }
    }

    SetLastError(saved_err);
    return p;
}

void *__cdecl __current_exception(void) { return (void *)&vcr32_get_ptd()->cur_exc; }

void *__cdecl __current_exception_context(void) { return (void *)&vcr32_get_ptd()->cur_ctx; }

int __cdecl __uncaught_exceptions(void) { return vcr32_get_ptd()->uncaught_count; }

unsigned char __cdecl __uncaught_exception(void)
{
    return vcr32_get_ptd()->uncaught_count > 0 ? 1 : 0;
}

int *__cdecl __processing_throw(void) { return &vcr32_get_ptd()->processing_throw; }

void *__cdecl _set_se_translator(void *fn)
{
    VCR32_PTD *ptd = vcr32_get_ptd();
    void *prev = ptd->se_translator;
    ptd->se_translator = fn;
    return prev;
}

/* --------------------------------------------------- purecall & terminate */

typedef void(__cdecl *purecall_handler_t)(void);
typedef void(__cdecl *vcr32_term_fn)(void);
static purecall_handler_t g_purecall_handler = NULL;

void __cdecl __std_terminate(void)
{
    HMODULE ucrt = GetModuleHandleA("ucrtbase.dll");
    if (ucrt) {
        vcr32_term_fn fn = (vcr32_term_fn)GetProcAddress(ucrt, "terminate");
        if (fn) {
            fn();
        }
    }

    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
}

purecall_handler_t __cdecl _set_purecall_handler(purecall_handler_t fn)
{
    return (purecall_handler_t)_InterlockedExchange((volatile LONG *)&g_purecall_handler,
                                                    (LONG)(ULONG_PTR)fn);
}

int __cdecl _purecall(void)
{
    purecall_handler_t fn = (purecall_handler_t)(ULONG_PTR)_InterlockedCompareExchange(
        (volatile LONG *)&g_purecall_handler, 0, 0);
    if (fn) {
        fn();
    }

    __std_terminate();
    return 0;
}

/* --------------------------------------------------- 32-bit setjmp / longjmp */

/* x86 _JUMP_BUFFER register slot offsets (<setjmp.h>) */
#define JB32_OFF_EBP 0
#define JB32_OFF_EBX 4
#define JB32_OFF_EDI 8
#define JB32_OFF_ESI 12
#define JB32_OFF_ESP 16
#define JB32_OFF_EIP 20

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

/* --------------------------------------------------- std::exception helpers */

typedef struct _VCR32_STD_EXC {
    const char *_What;
    unsigned char _DoFree;
} VCR32_STD_EXC;

void __cdecl __std_exception_copy(const VCR32_STD_EXC *from, VCR32_STD_EXC *to)
{
    if (!to) {
        return;
    }

    to->_What = NULL;
    to->_DoFree = 0;

    if (!from || !from->_What) {
        return;
    }

    if (from->_DoFree) {
        size_t len = vcr_strlen(from->_What) + 1;

        char *copy = (char *)HeapAlloc(GetProcessHeap(), 0, len);
        if (copy) {
            memcpy(copy, from->_What, len);
            to->_What = copy;
            to->_DoFree = 1;
        }
    } else {
        to->_What = from->_What;
        to->_DoFree = 0;
    }
}

void __cdecl __std_exception_destroy(VCR32_STD_EXC *data)
{
    if (!data) {
        return;
    }

    if (data->_DoFree && data->_What) {
        HeapFree(GetProcessHeap(), 0, (void *)data->_What);
    }

    data->_What = NULL;
    data->_DoFree = 0;
}

/* --------------------------------------------------- std::type_info helpers */

/* Matches MSVC <vcruntime_typeinfo.h> __std_type_info_data (starts at TypeDescriptor + 4). */
typedef struct _VCR32_TYPE_INFO_DATA {
    const char *_UndecoratedName; /* offset 0 (TypeDescriptor + 4) */
    char _DecoratedName[1];       /* offset 4 (TypeDescriptor + 8); skip leading '.' at +9 */
} VCR32_TYPE_INFO_DATA;

typedef struct _VCR32_TYPE_INFO_NODE {
    void *_MemPtr;
    struct _VCR32_TYPE_INFO_NODE *_Next;
} VCR32_TYPE_INFO_NODE;

int __cdecl __std_type_info_compare(const VCR32_TYPE_INFO_DATA *lhs,
                                    const VCR32_TYPE_INFO_DATA *rhs)
{
    if (lhs == rhs) {
        return 0;
    }

    if (!lhs || !rhs) {
        return lhs ? 1 : -1;
    }

    const char *ln = lhs->_DecoratedName[0] ? lhs->_DecoratedName + 1 : lhs->_DecoratedName;
    const char *rn = rhs->_DecoratedName[0] ? rhs->_DecoratedName + 1 : rhs->_DecoratedName;
    return vcr_strcmp(ln, rn);
}

size_t __cdecl __std_type_info_hash(const VCR32_TYPE_INFO_DATA *rhs)
{
    /* FNV-1a 32-bit over decorated name skipping leading '.' (TypeDescriptor + 9). */
    uint32_t h = 2166136261u;

    if (!rhs) {
        return (size_t)h;
    }

    const unsigned char *p =
        (const unsigned char *)(rhs->_DecoratedName[0] ? rhs->_DecoratedName + 1
                                                       : rhs->_DecoratedName);
    while (*p) {
        h ^= (uint32_t)*p++;
        h *= 16777619u;
    }
    return (size_t)h;
}

const char *__cdecl __std_type_info_name(VCR32_TYPE_INFO_DATA *data, VCR32_TYPE_INFO_NODE *root)
{
    (void)root;

    if (!data) {
        return "";
    }

    if (data->_UndecoratedName) {
        return data->_UndecoratedName;
    }

    return data->_DecoratedName;
}

void __cdecl __std_type_info_destroy_list(VCR32_TYPE_INFO_NODE *root)
{
    if (!root) {
        return;
    }

    VCR32_TYPE_INFO_NODE *cur = root->_Next;
    root->_Next = NULL;
    while (cur) {
        VCR32_TYPE_INFO_NODE *next = cur->_Next;

        if (cur->_MemPtr) {
            HeapFree(GetProcessHeap(), 0, cur->_MemPtr);
        }

        HeapFree(GetProcessHeap(), 0, cur);
        cur = next;
    }
}

/* --------------------------------------------------- PMD pointer adjustment */

static ptrdiff_t vcr32_pmd_offset(const char *obj, const VCR32_PMD *pmd)
{
    ptrdiff_t off = (ptrdiff_t)pmd->mdisp;

    if (pmd->pdisp >= 0) {
        const char *vbptr = *(const char *const *)(obj + pmd->pdisp);
        int32_t vboff = *(const int32_t *)(vbptr + pmd->vdisp);
        off += (ptrdiff_t)pmd->pdisp + (ptrdiff_t)vboff;
    }

    return off;
}

void *__cdecl vcr32_adjust_pointer(void *obj, const VCR32_PMD *pmd)
{
    if (!obj || !pmd) {
        return obj;
    }

    return (char *)obj + vcr32_pmd_offset((const char *)obj, pmd);
}

/* --------------------------------------------------- Built-in bad_cast / bad_typeid */

/* Layout matches MSVC x86 std::exception (vptr + const char * + bool + pad = 12 bytes). */
typedef struct _VCR32_STD_EXC_OBJ {
    const void *const *vtable;
    const char *what;
    unsigned char do_free;
    unsigned char pad[3];
} VCR32_STD_EXC_OBJ;

typedef char vcr32_std_exc_size_check[sizeof(VCR32_STD_EXC_OBJ) == 12 ? 1 : -1];

/* __fastcall with 1 arg matches 0-stack-arg __thiscall (ECX = this, ret 0). */
static const char *__fastcall vcr32_exc_what(const VCR32_STD_EXC_OBJ *self)
{
    return (self && self->what) ? self->what : "Unknown exception";
}

static void __fastcall vcr32_exc_dtor(VCR32_STD_EXC_OBJ *self)
{
    if (!self) {
        return;
    }

    if (self->do_free && self->what) {
        HeapFree(GetProcessHeap(), 0, (void *)self->what);
    }

    self->what = NULL;
    self->do_free = 0;
}

/* __fastcall with dummy EDX matches 1-stack-arg __thiscall (ECX = this, [esp+4] = arg, ret 4). */
static void *__fastcall vcr32_exc_scalar_dtor(VCR32_STD_EXC_OBJ *self, uintptr_t unused_edx,
                                              unsigned int flags)
{
    (void)unused_edx;
    vcr32_exc_dtor(self);

    if ((flags & 1u) && self) {
        HeapFree(GetProcessHeap(), 0, self);
    }

    return self;
}

static void *__fastcall vcr32_exc_copy_ctor(VCR32_STD_EXC_OBJ *dst, uintptr_t unused_edx,
                                            const VCR32_STD_EXC_OBJ *src)
{
    (void)unused_edx;
    dst->vtable = src->vtable;
    dst->what = src->what;
    dst->do_free = 0;

    if (src->do_free && src->what) {
        size_t len = vcr_strlen(src->what) + 1;

        char *copy = (char *)HeapAlloc(GetProcessHeap(), 0, len);
        if (copy) {
            memcpy(copy, src->what, len);
            dst->what = copy;
            dst->do_free = 1;
        }
    }

    return dst;
}

typedef struct _VCR32_TD_STATIC {
    const void *pVFTable;
    void *spare;
    char name[32];
} VCR32_TD_STATIC;

static VCR32_TD_STATIC g_td32_exception = {NULL, NULL, ".?AVexception@std@@"};
static VCR32_TD_STATIC g_td32_bad_cast = {NULL, NULL, ".?AVbad_cast@std@@"};
static VCR32_TD_STATIC g_td32_bad_typeid = {NULL, NULL, ".?AVbad_typeid@std@@"};

static VCR32_RTTI_BASE_DESC g_bcd32_exception;
static const VCR32_RTTI_BASE_DESC *g_bca32_exception[1];
static VCR32_RTTI_CLASS_HIERARCHY g_chd32_exception;

static VCR32_RTTI_BASE_DESC g_bcd32_bad_cast;
static const VCR32_RTTI_BASE_DESC *g_bca32_bad_cast[2];
static VCR32_RTTI_CLASS_HIERARCHY g_chd32_bad_cast;
static VCR32_RTTI_COMPLETE_LOCATOR g_col32_bad_cast;

static VCR32_RTTI_BASE_DESC g_bcd32_bad_typeid;
static const VCR32_RTTI_BASE_DESC *g_bca32_bad_typeid[2];
static VCR32_RTTI_CLASS_HIERARCHY g_chd32_bad_typeid;
static VCR32_RTTI_COMPLETE_LOCATOR g_col32_bad_typeid;

static const void *const g_vcr32_bad_cast_vtable[3] = {
    (const void *)&g_col32_bad_cast,
    (const void *)vcr32_exc_scalar_dtor,
    (const void *)vcr32_exc_what,
};

static const void *const g_vcr32_bad_typeid_vtable[3] = {
    (const void *)&g_col32_bad_typeid,
    (const void *)vcr32_exc_scalar_dtor,
    (const void *)vcr32_exc_what,
};

static VCR32_CATCHABLE_TYPE g_ct32_exception;
static VCR32_CATCHABLE_TYPE g_ct32_bad_cast;
static VCR32_CATCHABLE_TYPE g_ct32_bad_typeid;

typedef struct _VCR32_CTA_2 {
    int32_t nCatchableTypes;
    const VCR32_CATCHABLE_TYPE *arrayOfCatchableTypes[2];
} VCR32_CTA_2;

static VCR32_CTA_2 g_cta32_bad_cast;
static VCR32_CTA_2 g_cta32_bad_typeid;
static VCR32_THROW_INFO g_ti32_bad_cast;
static VCR32_THROW_INFO g_ti32_bad_typeid;
static volatile LONG g_rtti32_throws_init = 0;

static void vcr32_init_rtti_throws(void)
{
    if (_InterlockedCompareExchange(&g_rtti32_throws_init, 1, 0) != 0) {
        while (_InterlockedCompareExchange(&g_rtti32_throws_init, 2, 2) != 2) {
            Sleep(0);
        }
        return;
    }

    g_bcd32_exception.pTypeDescriptor = (const VCR32_TYPE_DESCRIPTOR *)&g_td32_exception;
    g_bcd32_exception.numContainedBases = 0;
    g_bcd32_exception.where.mdisp = 0;
    g_bcd32_exception.where.pdisp = -1;
    g_bcd32_exception.where.vdisp = 0;
    g_bcd32_exception.attributes = BCD_HASPCHD;
    g_bcd32_exception.pClassDescriptor = &g_chd32_exception;
    g_bca32_exception[0] = &g_bcd32_exception;
    g_chd32_exception.signature = 0;
    g_chd32_exception.attributes = 0;
    g_chd32_exception.numBaseClasses = 1;
    g_chd32_exception.pBaseClassArray = g_bca32_exception;

    g_bcd32_bad_cast.pTypeDescriptor = (const VCR32_TYPE_DESCRIPTOR *)&g_td32_bad_cast;
    g_bcd32_bad_cast.numContainedBases = 1;
    g_bcd32_bad_cast.where.mdisp = 0;
    g_bcd32_bad_cast.where.pdisp = -1;
    g_bcd32_bad_cast.where.vdisp = 0;
    g_bcd32_bad_cast.attributes = BCD_HASPCHD;
    g_bcd32_bad_cast.pClassDescriptor = &g_chd32_bad_cast;
    g_bca32_bad_cast[0] = &g_bcd32_bad_cast;
    g_bca32_bad_cast[1] = &g_bcd32_exception;
    g_chd32_bad_cast.signature = 0;
    g_chd32_bad_cast.attributes = 0;
    g_chd32_bad_cast.numBaseClasses = 2;
    g_chd32_bad_cast.pBaseClassArray = g_bca32_bad_cast;
    g_col32_bad_cast.signature = 0;
    g_col32_bad_cast.offset = 0;
    g_col32_bad_cast.cdOffset = 0;
    g_col32_bad_cast.pTypeDescriptor = (const VCR32_TYPE_DESCRIPTOR *)&g_td32_bad_cast;
    g_col32_bad_cast.pClassDescriptor = &g_chd32_bad_cast;

    g_bcd32_bad_typeid.pTypeDescriptor = (const VCR32_TYPE_DESCRIPTOR *)&g_td32_bad_typeid;
    g_bcd32_bad_typeid.numContainedBases = 1;
    g_bcd32_bad_typeid.where.mdisp = 0;
    g_bcd32_bad_typeid.where.pdisp = -1;
    g_bcd32_bad_typeid.where.vdisp = 0;
    g_bcd32_bad_typeid.attributes = BCD_HASPCHD;
    g_bcd32_bad_typeid.pClassDescriptor = &g_chd32_bad_typeid;
    g_bca32_bad_typeid[0] = &g_bcd32_bad_typeid;
    g_bca32_bad_typeid[1] = &g_bcd32_exception;
    g_chd32_bad_typeid.signature = 0;
    g_chd32_bad_typeid.attributes = 0;
    g_chd32_bad_typeid.numBaseClasses = 2;
    g_chd32_bad_typeid.pBaseClassArray = g_bca32_bad_typeid;
    g_col32_bad_typeid.signature = 0;
    g_col32_bad_typeid.offset = 0;
    g_col32_bad_typeid.cdOffset = 0;
    g_col32_bad_typeid.pTypeDescriptor = (const VCR32_TYPE_DESCRIPTOR *)&g_td32_bad_typeid;
    g_col32_bad_typeid.pClassDescriptor = &g_chd32_bad_typeid;

    g_ct32_exception.properties = 0;
    g_ct32_exception.pType = (const VCR32_TYPE_DESCRIPTOR *)&g_td32_exception;
    g_ct32_exception.thisDisplacement.mdisp = 0;
    g_ct32_exception.thisDisplacement.pdisp = -1;
    g_ct32_exception.thisDisplacement.vdisp = 0;
    g_ct32_exception.sizeOrOffset = (int32_t)sizeof(VCR32_STD_EXC_OBJ);
    g_ct32_exception.copyFunction = (void *)vcr32_exc_copy_ctor;

    g_ct32_bad_cast = g_ct32_exception;
    g_ct32_bad_cast.pType = (const VCR32_TYPE_DESCRIPTOR *)&g_td32_bad_cast;

    g_ct32_bad_typeid = g_ct32_exception;
    g_ct32_bad_typeid.pType = (const VCR32_TYPE_DESCRIPTOR *)&g_td32_bad_typeid;

    g_cta32_bad_cast.nCatchableTypes = 2;
    g_cta32_bad_cast.arrayOfCatchableTypes[0] = &g_ct32_bad_cast;
    g_cta32_bad_cast.arrayOfCatchableTypes[1] = &g_ct32_exception;

    g_cta32_bad_typeid.nCatchableTypes = 2;
    g_cta32_bad_typeid.arrayOfCatchableTypes[0] = &g_ct32_bad_typeid;
    g_cta32_bad_typeid.arrayOfCatchableTypes[1] = &g_ct32_exception;

    g_ti32_bad_cast.attributes = 0;
    g_ti32_bad_cast.pmfnUnwind = (void *)vcr32_exc_dtor;
    g_ti32_bad_cast.pForwardCompat = NULL;
    g_ti32_bad_cast.pCatchableTypeArray = (const VCR32_CATCHABLE_TYPE_ARRAY *)&g_cta32_bad_cast;

    g_ti32_bad_typeid.attributes = 0;
    g_ti32_bad_typeid.pmfnUnwind = (void *)vcr32_exc_dtor;
    g_ti32_bad_typeid.pForwardCompat = NULL;
    g_ti32_bad_typeid.pCatchableTypeArray = (const VCR32_CATCHABLE_TYPE_ARRAY *)&g_cta32_bad_typeid;

    _InterlockedExchange(&g_rtti32_throws_init, 2);
}

static void vcr32_throw_bad_cast(void)
{
    vcr32_init_rtti_throws();
    VCR32_STD_EXC_OBJ obj;
    obj.vtable = &g_vcr32_bad_cast_vtable[1];
    obj.what = "Bad dynamic_cast";
    obj.do_free = 0;
    obj.pad[0] = 0;
    obj.pad[1] = 0;
    obj.pad[2] = 0;
    _CxxThrowException(&obj, &g_ti32_bad_cast);
}

static void vcr32_throw_bad_typeid(void)
{
    vcr32_init_rtti_throws();
    VCR32_STD_EXC_OBJ obj;
    obj.vtable = &g_vcr32_bad_typeid_vtable[1];
    obj.what = "Attempted a typeid of nullptr pointer";
    obj.do_free = 0;
    obj.pad[0] = 0;
    obj.pad[1] = 0;
    obj.pad[2] = 0;
    _CxxThrowException(&obj, &g_ti32_bad_typeid);
}

/* --------------------------------------------------- MSVC x86 RTTI */

static const VCR32_RTTI_COMPLETE_LOCATOR *rtti32_get_locator(const void *obj)
{
    const void *const *vtable = *(const void *const *const *)obj;

    if (!vtable) {
        return NULL;
    }

    return (const VCR32_RTTI_COMPLETE_LOCATOR *)vtable[-1];
}

static char *rtti32_complete_object(const void *obj, const VCR32_RTTI_COMPLETE_LOCATOR *loc)
{
    char *p = (char *)obj - loc->offset;

    if (loc->cdOffset) {
        int32_t disp = *(const int32_t *)((const char *)obj - loc->cdOffset);
        p -= disp;
    }

    return p;
}

static int rtti32_td_equal(const VCR32_TYPE_DESCRIPTOR *a, const VCR32_TYPE_DESCRIPTOR *b)
{
    if (a == b) {
        return 1;
    }

    if (!a || !b) {
        return 0;
    }

    return vcr_strcmp(a->name, b->name) == 0;
}

/* Returns 1 if (target_td, target_ptr) is a public base of (owner_obj, owner_chd). */
static int rtti32_find_public_base(const char *owner_obj,
                                   const VCR32_RTTI_CLASS_HIERARCHY *owner_chd,
                                   const VCR32_TYPE_DESCRIPTOR *target_td, const char *target_ptr)
{
    if (!owner_chd || !owner_chd->pBaseClassArray) {
        return 0;
    }

    const VCR32_RTTI_BASE_DESC *const *bca = owner_chd->pBaseClassArray;
    uint32_t nbases = owner_chd->numBaseClasses;
    for (uint32_t i = 0; i < nbases; i++) {
        const VCR32_RTTI_BASE_DESC *bcd = bca[i];
        if (!bcd) {
            continue;
        }

        if (bcd->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE | BCD_PRIVORPROTINCOMPOBJ)) {
            continue;
        }

        if (rtti32_td_equal(bcd->pTypeDescriptor, target_td) &&
            owner_obj + vcr32_pmd_offset(owner_obj, &bcd->where) == target_ptr) {
            return 1;
        }
    }
    return 0;
}

void *__cdecl __RTCastToVoid(void *inptr)
{
    if (!inptr) {
        return NULL;
    }

    const VCR32_RTTI_COMPLETE_LOCATOR *loc = rtti32_get_locator(inptr);
    if (!loc) {
        return NULL;
    }

    return rtti32_complete_object(inptr, loc);
}

void *__cdecl __RTtypeid(void *inptr)
{
    if (!inptr) {
        vcr32_throw_bad_typeid();
        return NULL;
    }

    const VCR32_RTTI_COMPLETE_LOCATOR *loc = rtti32_get_locator(inptr);
    if (!loc || !loc->pTypeDescriptor) {
        vcr32_throw_bad_typeid();
        return NULL;
    }

    return (void *)loc->pTypeDescriptor;
}

void *__cdecl __RTDynamicCast(void *inptr, long VfDelta, void *SrcType, void *TargetType,
                              int isReference)
{
    if (!inptr) {
        return NULL;
    }

    const VCR32_TYPE_DESCRIPTOR *src_td = (const VCR32_TYPE_DESCRIPTOR *)SrcType;
    const VCR32_TYPE_DESCRIPTOR *dst_td = (const VCR32_TYPE_DESCRIPTOR *)TargetType;

    const VCR32_RTTI_COMPLETE_LOCATOR *loc = rtti32_get_locator(inptr);
    if (!loc || !loc->pClassDescriptor || !loc->pClassDescriptor->pBaseClassArray) {
        if (isReference) {
            vcr32_throw_bad_cast();
        }

        return NULL;
    }

    char *complete = rtti32_complete_object(inptr, loc);
    const char *src_ptr = (const char *)inptr - VfDelta;
    ptrdiff_t in_off = src_ptr - complete;

    const VCR32_TYPE_DESCRIPTOR *comp_td = loc->pTypeDescriptor;
    const VCR32_RTTI_CLASS_HIERARCHY *chd = loc->pClassDescriptor;
    const VCR32_RTTI_BASE_DESC *const *bca = chd->pBaseClassArray;
    uint32_t nbases = chd->numBaseClasses;

    /* Fast path: target is the complete object type itself. */
    if (rtti32_td_equal(comp_td, dst_td)) {
        if (rtti32_find_public_base(complete, chd, src_td, src_ptr)) {
            return complete;
        }

        if (isReference) {
            vcr32_throw_bad_cast();
        }

        return NULL;
    }

    /* 1. Single inheritance fast path (attributes == 0). */
    if ((chd->attributes & 3u) == 0) {
        uint32_t src_idx = nbases;
        uint32_t dst_idx = nbases;
        for (uint32_t i = 0; i < nbases; i++) {
            const VCR32_RTTI_BASE_DESC *bcd = bca[i];
            if (!bcd) {
                continue;
            }

            if (src_idx == nbases && rtti32_td_equal(bcd->pTypeDescriptor, src_td) &&
                vcr32_pmd_offset(complete, &bcd->where) == in_off) {
                src_idx = i;
            }

            if (dst_idx == nbases && rtti32_td_equal(bcd->pTypeDescriptor, dst_td)) {
                dst_idx = i;
            }
        }

        if (src_idx < nbases && dst_idx < nbases) {
            const VCR32_RTTI_BASE_DESC *dst_bcd = bca[dst_idx];
            char *dst_obj = complete + vcr32_pmd_offset(complete, &dst_bcd->where);

            if (dst_idx == src_idx) {
                return dst_obj;
            } else if (dst_idx > src_idx) {
                /* Upcast: dst must be a public base of src. */
                const VCR32_RTTI_BASE_DESC *src_bcd = bca[src_idx];
                int ok = 1;

                if ((src_bcd->attributes & BCD_HASPCHD) && src_bcd->pClassDescriptor) {
                    ok = rtti32_find_public_base(src_ptr, src_bcd->pClassDescriptor, dst_td,
                                                 dst_obj);
                } else {
                    for (uint32_t k = src_idx + 1; k <= dst_idx; k++) {
                        if (bca[k]->attributes & BCD_PRIVORPROTBASE) {
                            ok = 0;
                            break;
                        }
                    }
                }

                if (ok) {
                    return dst_obj;
                }
            } else {
                /* Downcast: src must be a public base of dst. */
                int ok = 1;

                if ((dst_bcd->attributes & BCD_HASPCHD) && dst_bcd->pClassDescriptor) {
                    ok = rtti32_find_public_base(dst_obj, dst_bcd->pClassDescriptor, src_td,
                                                 src_ptr);
                } else {
                    for (uint32_t k = dst_idx + 1; k <= src_idx; k++) {
                        if (bca[k]->attributes & BCD_PRIVORPROTBASE) {
                            ok = 0;
                            break;
                        }
                    }
                }

                if (ok) {
                    return dst_obj;
                }
            }
        }

        if (isReference) {
            vcr32_throw_bad_cast();
        }

        return NULL;
    }

    /* 2. Multiple / virtual inheritance:
       (a) upcast/same within the specific (src_td, in_off) subobject,
       (b) downcast to a unique dst_td that publicly derives from (src_td, in_off),
       (c) crosscast across complete object when src is a public base of complete. */
    char *found = NULL;
    int ambiguous = 0;

    /* (a) Upcast / same type within src_td subobject */
    for (uint32_t i = 0; i < nbases; i++) {
        const VCR32_RTTI_BASE_DESC *bcd = bca[i];
        if (!bcd) {
            continue;
        }

        if (rtti32_td_equal(bcd->pTypeDescriptor, src_td) &&
            vcr32_pmd_offset(complete, &bcd->where) == in_off) {
            if ((bcd->attributes & BCD_HASPCHD) && bcd->pClassDescriptor &&
                bcd->pClassDescriptor->pBaseClassArray) {
                const VCR32_RTTI_CLASS_HIERARCHY *src_chd = bcd->pClassDescriptor;
                const VCR32_RTTI_BASE_DESC *const *src_bca = src_chd->pBaseClassArray;
                for (uint32_t j = 0; j < src_chd->numBaseClasses; j++) {
                    const VCR32_RTTI_BASE_DESC *sub = src_bca[j];
                    if (!sub) {
                        continue;
                    }

                    if (sub->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE |
                                           BCD_PRIVORPROTINCOMPOBJ | BCD_AMBIGUOUS)) {
                        continue;
                    }

                    if (rtti32_td_equal(sub->pTypeDescriptor, dst_td)) {
                        char *cand = (char *)src_ptr + vcr32_pmd_offset(src_ptr, &sub->where);
                        if (found && found != cand) {
                            ambiguous = 1;
                            break;
                        }

                        found = cand;
                    }
                }
            } else {
                uint32_t end = i + bcd->numContainedBases;
                if (end >= nbases) {
                    end = nbases - 1;
                }

                for (uint32_t j = i; j <= end; j++) {
                    const VCR32_RTTI_BASE_DESC *sub = bca[j];
                    if (!sub) {
                        continue;
                    }

                    if (sub->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE)) {
                        continue;
                    }

                    if (rtti32_td_equal(sub->pTypeDescriptor, dst_td)) {
                        char *cand = complete + vcr32_pmd_offset(complete, &sub->where);
                        if (found && found != cand) {
                            ambiguous = 1;
                            break;
                        }

                        found = cand;
                    }
                }
            }

            if (found && !ambiguous) {
                return found;
            }

            if (ambiguous) {
                if (isReference) {
                    vcr32_throw_bad_cast();
                }

                return NULL;
            }

            break;
        }
    }

    /* (b) Downcast: find a unique dst_td subobject that publicly contains (src_td, in_off). */
    found = NULL;
    ambiguous = 0;
    for (uint32_t i = 0; i < nbases; i++) {
        const VCR32_RTTI_BASE_DESC *bcd = bca[i];
        if (!bcd || !rtti32_td_equal(bcd->pTypeDescriptor, dst_td)) {
            continue;
        }

        char *cand = complete + vcr32_pmd_offset(complete, &bcd->where);
        int matched = 0;

        if ((bcd->attributes & BCD_HASPCHD) && bcd->pClassDescriptor) {
            matched = rtti32_find_public_base(cand, bcd->pClassDescriptor, src_td, src_ptr);
        } else {
            uint32_t end = i + bcd->numContainedBases;
            if (end >= nbases) {
                end = nbases - 1;
            }

            for (uint32_t j = i; j <= end; j++) {
                const VCR32_RTTI_BASE_DESC *sub = bca[j];
                if (!sub) {
                    continue;
                }

                if (sub->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE)) {
                    continue;
                }

                if (rtti32_td_equal(sub->pTypeDescriptor, src_td) &&
                    vcr32_pmd_offset(complete, &sub->where) == in_off) {
                    matched = 1;
                    break;
                }
            }
        }

        if (matched) {
            if (found && found != cand) {
                ambiguous = 1;
                break;
            }

            found = cand;
        }
    }

    if (found && !ambiguous) {
        return found;
    }

    if (ambiguous) {
        if (isReference) {
            vcr32_throw_bad_cast();
        }

        return NULL;
    }

    /* (c) Crosscast: requires (src_td, in_off) and dst_td to be unambiguous public bases of
     * complete. */
    if (rtti32_find_public_base(complete, chd, src_td, src_ptr)) {
        found = NULL;
        ambiguous = 0;
        for (uint32_t i = 0; i < nbases; i++) {
            const VCR32_RTTI_BASE_DESC *bcd = bca[i];
            if (!bcd) {
                continue;
            }

            if (bcd->attributes &
                (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE | BCD_PRIVORPROTINCOMPOBJ | BCD_AMBIGUOUS)) {
                continue;
            }

            if (rtti32_td_equal(bcd->pTypeDescriptor, dst_td)) {
                char *cand = complete + vcr32_pmd_offset(complete, &bcd->where);
                if (found && found != cand) {
                    ambiguous = 1;
                    break;
                }

                found = cand;
            }
        }

        if (found && !ambiguous) {
            return found;
        }
    }

    if (isReference) {
        vcr32_throw_bad_cast();
    }

    return NULL;
}

/* --------------------------------------------------- x86 EH asm trampolines */

static __declspec(naked) void __cdecl vcr32_call_dtor(void *dtor, void *obj)
{
    __asm {
        push ebp
        mov  ebp, esp
        push ebx
        push esi
        push edi
        mov  ecx, [ebp + 12]
        call dword ptr [ebp + 8]
        pop  edi
        pop  esi
        pop  ebx
        pop  ebp
        ret
    }
}

static __declspec(naked) void __cdecl vcr32_call_copy_ctor(void *ctor, void *dst, void *src)
{
    __asm {
        push ebp
        mov  ebp, esp
        push ebx
        push esi
        push edi
        push dword ptr [ebp + 16]
        mov  ecx, [ebp + 12]
        call dword ptr [ebp + 8]
        pop  edi
        pop  esi
        pop  ebx
        pop  ebp
        ret
    }
}

static __declspec(naked) void __cdecl vcr32_call_copy_ctor_vb(void *ctor, void *dst, void *src,
                                                              int most_derived)
{
    __asm {
        push ebp
        mov  ebp, esp
        push ebx
        push esi
        push edi
        push dword ptr [ebp + 20]
        push dword ptr [ebp + 16]
        mov  ecx, [ebp + 12]
        call dword ptr [ebp + 8]
        pop  edi
        pop  esi
        pop  ebx
        pop  ebp
        ret
    }
}

static
    __declspec(naked) void __cdecl vcr32_call_unwind_funclet(void *funclet, void *establisher_ebp)
{
    __asm {
        push ebp
        mov  ebp, esp
        push ebx
        push esi
        push edi
        mov  eax, [ebp + 8]
        mov  ebp, [ebp + 12]
        call eax
        pop  edi
        pop  esi
        pop  ebx
        pop  ebp
        ret
    }
}

static
    __declspec(naked) void *__cdecl vcr32_call_catch_funclet(void *funclet, void *establisher_ebp)
{
    __asm {
        push ebp
        mov  ebp, esp
        push ebx
        push esi
        push edi
        mov  eax, [ebp + 8]
        mov  ebp, [ebp + 12]
        call eax
        pop  edi
        pop  esi
        pop  ebx
        pop  ebp
        ret
    }
}

static
    __declspec(naked) void __cdecl vcr32_jump_continuation(void *cont_addr, void *establisher_ebp,
                                                           DWORD target_esp)
{
    __asm {
        mov  eax, [esp + 4]
        mov  ebp, [esp + 8]
        mov  esp, [esp + 12]
        jmp  eax
    }
}

/* --------------------------------------------------- 32-bit C++ EH core */

static int vcr32_is_cxx_exception(const EXCEPTION_RECORD *rec)
{
    return rec && rec->ExceptionCode == VCR32_CXX_EXCEPTION_CODE && rec->NumberParameters >= 3 &&
           (rec->ExceptionInformation[0] == VCR32_EH_MAGIC_NUMBER1 ||
            rec->ExceptionInformation[0] == VCR32_EH_MAGIC_NUMBER2 ||
            rec->ExceptionInformation[0] == VCR32_EH_MAGIC_NUMBER3 ||
            rec->ExceptionInformation[0] == VCR32_EH_PURE_MAGIC);
}

static void vcr32_destroy_cxx_obj(const EXCEPTION_RECORD *rec)
{
    if (!vcr32_is_cxx_exception(rec)) {
        return;
    }

    void *obj = (void *)rec->ExceptionInformation[1];

    const VCR32_THROW_INFO *ti = (const VCR32_THROW_INFO *)rec->ExceptionInformation[2];
    if (!obj || !ti || !ti->pmfnUnwind) {
        return;
    }

    vcr32_call_dtor(ti->pmfnUnwind, obj);
}

void __cdecl __DestructExceptionObject(PEXCEPTION_RECORD pExcept, unsigned char fThrowNotAllowed)
{
    (void)fThrowNotAllowed;

    if (!vcr32_is_cxx_exception(pExcept)) {
        return;
    }

    vcr32_destroy_cxx_obj(pExcept);
}

void __stdcall _CxxThrowException(void *pExceptionObject, const VCR32_THROW_INFO *pThrowInfo)
{
    VCR32_PTD *ptd = vcr32_get_ptd();
    ULONG_PTR params[3];

    if (!pExceptionObject && !pThrowInfo) {
        if (!ptd->cur_exc) {
            __std_terminate();
            return;
        }

        if (!vcr32_is_cxx_exception(ptd->cur_exc)) {
            RaiseException(ptd->cur_exc->ExceptionCode,
                           ptd->cur_exc->ExceptionFlags & ~VCR32_EXCEPTION_UNWIND,
                           ptd->cur_exc->NumberParameters, ptd->cur_exc->ExceptionInformation);
            __std_terminate();
            return;
        }

        void *rethrow_obj = (void *)ptd->cur_exc->ExceptionInformation[1];
        for (VCR32_CATCH_FRAME *cf = ptd->catch_top; cf; cf = cf->prev) {
            if (cf->exc_obj == rethrow_obj) {
                cf->rethrown = 1;
            }
        }
        params[0] = ptd->cur_exc->ExceptionInformation[0];
        params[1] = ptd->cur_exc->ExceptionInformation[1];
        params[2] = ptd->cur_exc->ExceptionInformation[2];
    } else {
        params[0] = VCR32_EH_MAGIC_NUMBER1;
        params[1] = (ULONG_PTR)pExceptionObject;
        params[2] = (ULONG_PTR)pThrowInfo;
    }

    ptd->uncaught_count++;
    RaiseException(VCR32_CXX_EXCEPTION_CODE, EXCEPTION_NONCONTINUABLE, 3, params);
    __std_terminate();
}

static int vcr32_match_type(const VCR32_TYPE_DESCRIPTOR *catch_td, uint32_t catch_adj,
                            const VCR32_THROW_INFO *ti, const VCR32_CATCHABLE_TYPE **out_ct)
{
    if (!catch_td || catch_td->name[0] == '\0') {
        if (out_ct) {
            *out_ct = NULL;
        }

        return 1;
    }

    if (!ti || !ti->pCatchableTypeArray) {
        return 0;
    }

    if ((ti->attributes & TI_IsConst) && !(catch_adj & HT_IsConst)) {
        return 0;
    }

    if ((ti->attributes & TI_IsVolatile) && !(catch_adj & HT_IsVolatile)) {
        return 0;
    }

    if ((ti->attributes & TI_IsUnaligned) && !(catch_adj & HT_IsUnaligned)) {
        return 0;
    }

    const VCR32_CATCHABLE_TYPE_ARRAY *cta = ti->pCatchableTypeArray;
    for (int32_t i = 0; i < cta->nCatchableTypes; i++) {
        const VCR32_CATCHABLE_TYPE *ct = cta->arrayOfCatchableTypes[i];
        if (!ct || !ct->pType) {
            continue;
        }

        if (ct->pType == catch_td || vcr_strcmp(ct->pType->name, catch_td->name) == 0) {
            if ((ct->properties & CT_ByReferenceOnly) && !(catch_adj & HT_IsReference)) {
                continue;
            }

            if (out_ct) {
                *out_ct = ct;
            }

            return 1;
        }
    }
    return 0;
}

static void vcr32_build_catch_object(void *catch_slot, uint32_t catch_adj, void *thrown_obj,
                                     const VCR32_CATCHABLE_TYPE *ct)
{
    if (!catch_slot || !thrown_obj || !ct) {
        return;
    }

    if (catch_adj & HT_IsReference) {
        if (ct->properties & CT_IsSimpleType) {
            if (ct->sizeOrOffset == (int32_t)sizeof(void *) &&
                (ct->thisDisplacement.mdisp != 0 || ct->thisDisplacement.pdisp >= 0) &&
                *(void **)thrown_obj != NULL) {
                *(void **)thrown_obj =
                    vcr32_adjust_pointer(*(void **)thrown_obj, &ct->thisDisplacement);
            }

            *(void **)catch_slot = thrown_obj;
        } else {
            *(void **)catch_slot = vcr32_adjust_pointer(thrown_obj, &ct->thisDisplacement);
        }

        return;
    }

    if (ct->properties & CT_IsSimpleType) {
        if (ct->sizeOrOffset > 0) {
            memcpy(catch_slot, thrown_obj, (size_t)ct->sizeOrOffset);
        }

        if (ct->sizeOrOffset == (int32_t)sizeof(void *) &&
            (ct->thisDisplacement.mdisp != 0 || ct->thisDisplacement.pdisp >= 0) &&
            *(void **)catch_slot != NULL) {
            *(void **)catch_slot =
                vcr32_adjust_pointer(*(void **)catch_slot, &ct->thisDisplacement);
        }

        return;
    }

    void *adj = vcr32_adjust_pointer(thrown_obj, &ct->thisDisplacement);

    if (!ct->copyFunction) {
        if (ct->sizeOrOffset > 0) {
            memcpy(catch_slot, adj, (size_t)ct->sizeOrOffset);
        }
    } else if (ct->properties & CT_HasVirtualBase) {
        vcr32_call_copy_ctor_vb(ct->copyFunction, catch_slot, adj, 1);
    } else {
        vcr32_call_copy_ctor(ct->copyFunction, catch_slot, adj);
    }
}

/* --------------------------------------------------- FH3 (__CxxFrameHandler3) */

static void fh3_unwind_to_state(const FH3_FUNC_INFO32 *fi, EH_REG_NODE32 *rnode,
                                char *establisher_ebp, int32_t target_state)
{
    if (!fi->pUnwindMap) {
        return;
    }

    const FH3_UNWIND_MAP_ENTRY32 *umap = fi->pUnwindMap;
    while (rnode->state > target_state && rnode->state >= 0 && rnode->state < fi->maxState) {
        int32_t s = rnode->state;
        int32_t next_state = umap[s].toState;
        void *action = umap[s].action;
        rnode->state = next_state;

        if (action) {
            vcr32_call_unwind_funclet(action, establisher_ebp);
        }
    }
}

/* SEH registration node pushed on fs:[0] around a running catch funclet so
   nested try blocks inside the catch are searched and abnormal exits unwind
   PTD state, destroy the caught exception (unless rethrown), and restore
   the enclosing frame's saved ESP at [ebp - 16]. */
typedef struct _VCR32_CATCH_GUARD_RN {
    EH_REG_NODE32 *next;
    void *handler;
    const FH3_FUNC_INFO32 *fi;
    EH_REG_NODE32 *orig_rnode;
    char *establisher_ebp;
    DWORD saved_esp;
    const FH3_TRY_BLOCK32 *enclosing_tb;
    PEXCEPTION_RECORD orig_exc;
    PCONTEXT orig_ctx;
    PEXCEPTION_RECORD prev_exc;
    PCONTEXT prev_ctx;
    VCR32_CATCH_FRAME catch_frame;
    int is_cxx;
    int cleaned_up;
} VCR32_CATCH_GUARD_RN;

static int vcr32_fh3_search(const FH3_FUNC_INFO32 *fi, PEXCEPTION_RECORD rec,
                            EH_REG_NODE32 *orig_rnode, char *establisher_ebp, PVOID unwind_target,
                            const FH3_TRY_BLOCK32 *enclosing_tb, PCONTEXT ctx);

static void vcr32_catch_guard_cleanup(VCR32_CATCH_GUARD_RN *guard, int abnormal)
{
    if (guard->cleaned_up) {
        return;
    }

    guard->cleaned_up = 1;

    VCR32_PTD *ptd = vcr32_get_ptd();
    ptd->catch_top = guard->catch_frame.prev;
    ptd->cur_exc = guard->prev_exc;
    ptd->cur_ctx = guard->prev_ctx;

    if (abnormal) {
        *(DWORD *)(guard->establisher_ebp - 16) = guard->saved_esp;
    }

    if (guard->is_cxx && guard->catch_frame.exc_obj) {
        int keep_for_rethrow = (guard->catch_frame.rethrown && abnormal);
        int owned_by_outer = 0;
        for (VCR32_CATCH_FRAME *cf = ptd->catch_top; cf; cf = cf->prev) {
            if (cf->exc_obj == guard->catch_frame.exc_obj) {
                owned_by_outer = 1;

                if (!keep_for_rethrow) {
                    cf->rethrown = 0;
                }
            }
        }

        if (!keep_for_rethrow && !owned_by_outer) {
            vcr32_destroy_cxx_obj(guard->orig_exc);
        }
    }
}

static int __cdecl vcr32_catch_guard_handler(PEXCEPTION_RECORD rec, PVOID frame, PCONTEXT ctx,
                                             PVOID disp)
{
    (void)disp;

    VCR32_CATCH_GUARD_RN *guard = (VCR32_CATCH_GUARD_RN *)frame;
    if (!rec || !guard) {
        return ExceptionContinueSearch;
    }

    if (rec->ExceptionFlags & VCR32_EXCEPTION_UNWIND) {
        vcr32_catch_guard_cleanup(guard, 1);
        return ExceptionContinueSearch;
    }

    return vcr32_fh3_search(guard->fi, rec, guard->orig_rnode, guard->establisher_ebp, (PVOID)guard,
                            guard->enclosing_tb, ctx);
}

static void vcr32_execute_catch(const FH3_FUNC_INFO32 *fi, PEXCEPTION_RECORD rec, PCONTEXT ctx,
                                EH_REG_NODE32 *orig_rnode, char *establisher_ebp,
                                PVOID unwind_target, const FH3_TRY_BLOCK32 *tb,
                                const FH3_HANDLER_TYPE32 *h, const VCR32_CATCHABLE_TYPE *matched_ct,
                                int is_cxx)
{
    /* 1. Unwind inner frames on fs:[0] down to unwind_target. */
    EXCEPTION_RECORD unwind_rec = *rec;
    unwind_rec.ExceptionFlags |= VCR32_EXCEPTION_UNWINDING;
    RtlUnwind(unwind_target, NULL, &unwind_rec, NULL);

    /* 2. Unwind local objects in orig_rnode constructed inside this try block. */
    fh3_unwind_to_state(fi, orig_rnode, establisher_ebp, tb->tryLow - 1);
    int32_t post_unwind_state = orig_rnode->state;

    /* 3. Save enclosing frame ESP before catch funclet can overwrite [ebp - 16]. */
    DWORD saved_esp = *(DWORD *)(establisher_ebp - 16);

    /* 4. Advance state to the catch block's base state. */
    orig_rnode->state = tb->tryHigh + 1;

    /* 5. Update PTD and push catch guard frame onto fs:[0]. */
    VCR32_PTD *ptd = vcr32_get_ptd();
    VCR32_CATCH_GUARD_RN guard;
    memset(&guard, 0, sizeof(guard));
    guard.next = (EH_REG_NODE32 *)(ULONG_PTR)__readfsdword(0);
    guard.handler = (void *)vcr32_catch_guard_handler;
    guard.fi = fi;
    guard.orig_rnode = orig_rnode;
    guard.establisher_ebp = establisher_ebp;
    guard.saved_esp = saved_esp;
    guard.enclosing_tb = tb;
    guard.orig_exc = rec;
    guard.orig_ctx = ctx;
    guard.prev_exc = ptd->cur_exc;
    guard.prev_ctx = ptd->cur_ctx;
    guard.is_cxx = is_cxx;
    guard.cleaned_up = 0;

    if (is_cxx && ptd->uncaught_count > 0) {
        ptd->uncaught_count--;
    }

    ptd->cur_exc = rec;
    ptd->cur_ctx = ctx;

    guard.catch_frame.prev = ptd->catch_top;
    guard.catch_frame.exc_obj = is_cxx ? (void *)rec->ExceptionInformation[1] : NULL;
    guard.catch_frame.rethrown = 0;
    ptd->catch_top = &guard.catch_frame;

    __writefsdword(0, (DWORD)(ULONG_PTR)&guard);

    /* 6. Copy/bind caught exception object into the catch variable slot. */
    if (is_cxx && h->dispCatchObj != 0 && matched_ct != NULL) {
        vcr32_build_catch_object(establisher_ebp + h->dispCatchObj, h->adjectives,
                                 (void *)rec->ExceptionInformation[1], matched_ct);
    }

    /* 7. Execute catch handler funclet (returns continuation address in EAX). */
    void *cont_addr = vcr32_call_catch_funclet(h->addressOfHandler, establisher_ebp);

    /* 8. Normal return: unlink guard, clean up PTD and thrown object, resume. */
    __writefsdword(0, (DWORD)(ULONG_PTR)guard.next);
    vcr32_catch_guard_cleanup(&guard, 0);

    orig_rnode->state = post_unwind_state;
    *(DWORD *)(establisher_ebp - 16) = saved_esp;
    vcr32_jump_continuation(cont_addr, establisher_ebp, saved_esp);
}

static int vcr32_fh3_search(const FH3_FUNC_INFO32 *fi, PEXCEPTION_RECORD rec,
                            EH_REG_NODE32 *orig_rnode, char *establisher_ebp, PVOID unwind_target,
                            const FH3_TRY_BLOCK32 *enclosing_tb, PCONTEXT ctx)
{
    uint32_t magic = fi->magicNumber & 0x1FFFFFFFu;
    int is_cxx = vcr32_is_cxx_exception(rec);
    int32_t eh_flags = (magic >= VCR32_EH_MAGIC_NUMBER3) ? fi->EHFlags : 0;

    if ((eh_flags & 1) && !is_cxx) {
        return ExceptionContinueSearch;
    }

    int32_t cur_state = orig_rnode->state;
    const VCR32_THROW_INFO *ti =
        is_cxx ? (const VCR32_THROW_INFO *)rec->ExceptionInformation[2] : NULL;

    if (fi->nTryBlocks && fi->pTryBlockMap) {
        const FH3_TRY_BLOCK32 *tbs = fi->pTryBlockMap;
        for (uint32_t i = 0; i < fi->nTryBlocks; i++) {
            const FH3_TRY_BLOCK32 *tb = &tbs[i];

            if (enclosing_tb) {
                if (tb->tryLow <= enclosing_tb->tryHigh ||
                    tb->catchHigh > enclosing_tb->catchHigh) {
                    continue;
                }
            }

            if (cur_state < tb->tryLow || cur_state > tb->tryHigh) {
                continue;
            }

            if (!tb->pHandlerArray) {
                continue;
            }

            for (int32_t j = 0; j < tb->nCatches; j++) {
                const FH3_HANDLER_TYPE32 *h = &tb->pHandlerArray[j];
                const VCR32_TYPE_DESCRIPTOR *catch_td = h->pType;
                const VCR32_CATCHABLE_TYPE *matched_ct = NULL;

                int matched = 0;

                if (!catch_td || catch_td->name[0] == '\0') {
                    matched = 1;
                } else if (is_cxx) {
                    matched = vcr32_match_type(catch_td, h->adjectives, ti, &matched_ct);
                }

                if (matched) {
                    vcr32_execute_catch(fi, rec, ctx, orig_rnode, establisher_ebp, unwind_target,
                                        tb, h, matched_ct, is_cxx);
                }
            }
        }
    }

    if (!enclosing_tb && (eh_flags & 4) && is_cxx) {
        __std_terminate();
    }

    return ExceptionContinueSearch;
}

static int __cdecl vcr32_fh3_impl(const FH3_FUNC_INFO32 *fi, PEXCEPTION_RECORD rec,
                                  EH_REG_NODE32 *rnode, PCONTEXT ctx, void *disp)
{
    (void)disp;

    if (!fi || !rec || !rnode) {
        return ExceptionContinueSearch;
    }

    uint32_t magic = fi->magicNumber & 0x1FFFFFFFu;
    if (magic < VCR32_EH_MAGIC_NUMBER1 || magic > VCR32_EH_MAGIC_NUMBER3) {
        return ExceptionContinueSearch;
    }

    char *establisher_ebp = (char *)rnode + 12;

    if (rec->ExceptionFlags & VCR32_EXCEPTION_UNWIND) {
        fh3_unwind_to_state(fi, rnode, establisher_ebp, -1);
        return ExceptionContinueSearch;
    }

    return vcr32_fh3_search(fi, rec, rnode, establisher_ebp, (PVOID)rnode, NULL, ctx);
}

/* MSVC x86 custom convention: FuncInfo32 * is passed in EAX; remaining 4 args on stack. */
__declspec(naked) int __cdecl __CxxFrameHandler3(void *rec, void *rnode, void *ctx, void *disp)
{
    __asm {
        cld
        push dword ptr [esp + 16]
        push dword ptr [esp + 16]
        push dword ptr [esp + 16]
        push dword ptr [esp + 16]
        push eax
        call vcr32_fh3_impl
        add  esp, 20
        ret
    }
}

/* --------------------------------------------------- Auxiliary C++ EH APIs */

int __cdecl __CxxDetectRethrow(void *e)
{
    if (!e) {
        return 0;
    }

    PEXCEPTION_RECORD rec = *(PEXCEPTION_RECORD *)e;
    if (vcr32_is_cxx_exception(rec) && rec->ExceptionInformation[2] == 0) {
        return 1;
    }

    return 0;
}

int __cdecl __CxxExceptionFilter(void *ppExcept, void *pType, int adjectives, void *pBuildObj)
{
    if (!ppExcept) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    PEXCEPTION_RECORD rec = *(PEXCEPTION_RECORD *)ppExcept;
    if (!vcr32_is_cxx_exception(rec)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const VCR32_TYPE_DESCRIPTOR *td = (const VCR32_TYPE_DESCRIPTOR *)pType;
    const VCR32_THROW_INFO *ti = (const VCR32_THROW_INFO *)rec->ExceptionInformation[2];

    const VCR32_CATCHABLE_TYPE *ct = NULL;
    if (!vcr32_match_type(td, (uint32_t)adjectives, ti, &ct)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (pBuildObj && ct) {
        vcr32_build_catch_object(pBuildObj, (uint32_t)adjectives,
                                 (void *)rec->ExceptionInformation[1], ct);
    }

    return EXCEPTION_EXECUTE_HANDLER;
}

int __cdecl __CxxQueryExceptionSize(void) { return (int)sizeof(EXCEPTION_RECORD); }

int __cdecl __CxxRegisterExceptionObject(void *pExcept, void *pStorage)
{
    VCR32_PTD *ptd = vcr32_get_ptd();

    PEXCEPTION_RECORD *save = (PEXCEPTION_RECORD *)pStorage;
    if (save) {
        save[0] = ptd->cur_exc;
        save[1] = (PEXCEPTION_RECORD)ptd->cur_ctx;
    }

    ptd->cur_exc = (PEXCEPTION_RECORD)pExcept;
    return 1;
}

void __cdecl __CxxUnregisterExceptionObject(void *pStorage, int rethrow)
{
    VCR32_PTD *ptd = vcr32_get_ptd();
    PEXCEPTION_RECORD cur = ptd->cur_exc;

    PEXCEPTION_RECORD *save = (PEXCEPTION_RECORD *)pStorage;
    if (save) {
        ptd->cur_exc = save[0];
        ptd->cur_ctx = (PCONTEXT)save[1];
    }

    if (!rethrow && cur) {
        vcr32_destroy_cxx_obj(cur);
    }
}

/* --------------------------------------------------- SEH / FH4 stubs */

int __cdecl _except_handler3(void *rec, void *frame, void *ctx, void *disp)
{
    (void)rec;
    (void)frame;
    (void)ctx;
    (void)disp;
    return ExceptionContinueSearch;
}

int __cdecl _except_handler4_common(void *cookie, void *check, void *rec, void *frame, void *ctx,
                                    void *disp)
{
    (void)cookie;
    (void)check;
    (void)rec;
    (void)frame;
    (void)ctx;
    (void)disp;
    return ExceptionContinueSearch;
}

int __cdecl __C_specific_handler(void *rec, void *frame, void *ctx, void *disp)
{
    (void)rec;
    (void)frame;
    (void)ctx;
    (void)disp;
    return ExceptionContinueSearch;
}

int __cdecl __CxxFrameHandler4(void *rec, void *frame, void *ctx, void *disp)
{
    (void)rec;
    (void)frame;
    (void)ctx;
    (void)disp;
    return ExceptionContinueSearch;
}

/* --------------------------------------------------- DllMain */

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;
    (void)reason;
    (void)reserved;
    return TRUE;
}

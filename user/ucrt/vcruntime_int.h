/* vcruntime_int.h -- Clean-room internal definitions for PetraOS vcruntime140.dll.
 * Compiled with /nodefaultlib, linking ONLY kernel32.lib.
 */
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <intrin.h>

#pragma warning(disable: 4100 4273)

/* MSVC x64 C++ exception code and magic values */
#define VCR_CXX_EXCEPTION_CODE      0xE06D7363u
#define VCR_EH_MAGIC_NUMBER1        0x19930520u
#define VCR_EH_MAGIC_NUMBER2        0x19930521u
#define VCR_EH_MAGIC_NUMBER3        0x19930522u
#define VCR_EH_PURE_MAGIC           0x19940000u
#define VCR_STATUS_LONGJUMP         0x80000026u
#define VCR_STATUS_CONSOLIDATE      0x80000029u

#define VCR_EXCEPTION_UNWIND        0x66u
#define VCR_EXCEPTION_TARGET_UNWIND 0x20u

/* MSVC x64 _JUMP_BUFFER (0x100 bytes) */
typedef struct _VCR_JUMP_BUFFER {
    ULONG64 Frame;
    ULONG64 Rbx;
    ULONG64 Rsp;
    ULONG64 Rbp;
    ULONG64 Rsi;
    ULONG64 Rdi;
    ULONG64 R12;
    ULONG64 R13;
    ULONG64 R14;
    ULONG64 R15;
    ULONG64 Rip;
    ULONG   MxCsr;
    USHORT  FpCsr;
    USHORT  Spare;
    M128A   Xmm6;
    M128A   Xmm7;
    M128A   Xmm8;
    M128A   Xmm9;
    M128A   Xmm10;
    M128A   Xmm11;
    M128A   Xmm12;
    M128A   Xmm13;
    M128A   Xmm14;
    M128A   Xmm15;
} VCR_JUMP_BUFFER;

typedef char vcr_jb_size_check[sizeof(VCR_JUMP_BUFFER) == 0x100 ? 1 : -1];

/* Pointer-to-member displacement (MSVC x64) */
typedef struct _VCR_PMD {
    int32_t mdisp;  /* member displacement */
    int32_t pdisp;  /* vbtable displacement (-1 if none) */
    int32_t vdisp;  /* displacement inside vbtable */
} VCR_PMD;

/* MSVC x64 TypeDescriptor */
typedef struct _VCR_TYPE_DESCRIPTOR {
    const void *pVFTable;
    void       *spare;
    char        name[1];
} VCR_TYPE_DESCRIPTOR;

/* MSVC x64 CatchableType (all pointers are 32-bit RVAs from throw image base) */
#define CT_IsSimpleType     0x00000001u
#define CT_ByReferenceOnly  0x00000002u
#define CT_HasVirtualBase   0x00000004u
#define CT_IsWinRTHandle    0x00000008u
#define CT_IsStdBadAlloc    0x00000010u

typedef struct _VCR_CATCHABLE_TYPE {
    uint32_t properties;
    int32_t  pType;          /* RVA -> VCR_TYPE_DESCRIPTOR */
    VCR_PMD  thisDisplacement;
    int32_t  sizeOrOffset;
    int32_t  copyFunction;   /* RVA -> copy ctor */
} VCR_CATCHABLE_TYPE;

typedef struct _VCR_CATCHABLE_TYPE_ARRAY {
    int32_t nCatchableTypes;
    int32_t arrayOfCatchableTypes[1]; /* RVAs -> VCR_CATCHABLE_TYPE */
} VCR_CATCHABLE_TYPE_ARRAY;

/* MSVC x64 ThrowInfo */
#define TI_IsConst      0x01u
#define TI_IsVolatile   0x02u
#define TI_IsUnaligned  0x04u
#define TI_IsPure       0x08u
#define TI_IsWinRT      0x10u

typedef struct _VCR_THROW_INFO {
    uint32_t attributes;
    int32_t  pmfnUnwind;           /* RVA -> destructor(void *this) */
    int32_t  pForwardCompat;       /* RVA */
    int32_t  pCatchableTypeArray;  /* RVA -> VCR_CATCHABLE_TYPE_ARRAY */
} VCR_THROW_INFO;

/* Handler adjectives */
#define HT_IsConst      0x00000001u
#define HT_IsVolatile   0x00000002u
#define HT_IsUnaligned  0x00000004u
#define HT_IsReference  0x00000008u
#define HT_IsResumable  0x00000010u
#define HT_IsStdDotDot  0x00000040u
#define HT_IsComplusEh  0x80000000u

/* Active catch frame record (chained on stack via VcrPtd->catch_top) */
typedef struct _VCR_CATCH_FRAME {
    struct _VCR_CATCH_FRAME *prev;
    void     *establisher_frame; /* EstablisherFrame of frame/funclet hosting the try */
    void     *parent_frame;      /* Parent function EstablisherFrame */
    int32_t   try_low;           /* State frame was unwound to before entering catch */
    int32_t   catch_high;        /* Catch state for nested-throw search */
    void     *exc_obj;           /* Exception object owned by this catch */
    int       rethrown;          /* Non-zero if an inner throw rethrew this exception */
} VCR_CATCH_FRAME;

/* Per-thread data for vcruntime140.dll (allocated from internal SRW freelist) */
#define VCR_MAX_UNWOUND 8
typedef struct _VCR_PTD {
    struct _VCR_PTD   *free_next;
    PEXCEPTION_RECORD  cur_exc;
    PCONTEXT           cur_ctx;
    int                uncaught_count;
    int                processing_throw;
    void              *se_translator;
    VCR_CATCH_FRAME   *catch_top;
    int                unwound_depth;
    void              *unwound_frame[VCR_MAX_UNWOUND];
    int32_t            unwound_state[VCR_MAX_UNWOUND];
} VCR_PTD;

/* Internal PE image base symbol provided by MSVC linker */
extern IMAGE_DOS_HEADER __ImageBase;

/* Assembly helpers (vcruntime_asm.asm) */
void __declspec(noreturn) vcr_longjmp_direct(const VCR_JUMP_BUFFER *jb, int val);
void *vcr_call_funclet(void *funclet, void *establisher_frame);
void  vcr_call_dtor(void *dtor, void *obj);
void  vcr_call_copy_ctor(void *ctor, void *dst, void *src);
void  vcr_call_copy_ctor_vb(void *ctor, void *dst, void *src, int most_derived);

/* Internal string/memory helpers (vcruntime_mem.c) */
void *__cdecl memcpy(void *dst, const void *src, size_t n);
void *__cdecl memmove(void *dst, const void *src, size_t n);
void *__cdecl memset(void *dst, int c, size_t n);
int   __cdecl memcmp(const void *a, const void *b, size_t n);
int   vcr_strcmp(const char *a, const char *b);
size_t vcr_strlen(const char *s);

/* PTD & runtime helpers (vcruntime_rtti.c) */
VCR_PTD *vcr_get_ptd(void);
void     vcr_init_rtti_throws(void);
void __cdecl __std_terminate(void);

/* EH helpers (vcruntime_eh.c) */
void __cdecl _CxxThrowException(void *pExceptionObject, const VCR_THROW_INFO *pThrowInfo);
void __cdecl __DestructExceptionObject(PEXCEPTION_RECORD pExcept, unsigned char fThrowNotAllowed);
void *vcr_adjust_pointer(void *obj, const VCR_PMD *pmd);

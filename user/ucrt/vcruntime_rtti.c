/* vcruntime_rtti.c -- PTD, RTTI, std::exception, type_info,
 * longjmp, purecall, and terminate for PetraOS vcruntime140.dll.
 */
#include "vcruntime_int.h"

/* --------------------------------------------------- Per-thread data (PTD) */

static DWORD g_vcr_fls = FLS_OUT_OF_INDEXES;
static SRWLOCK g_ptd_lock = SRWLOCK_INIT;
static VCR_PTD *g_ptd_freelist = NULL;
static VCR_PTD g_ptd_fallback; /* emergency fallback if OOM */

static VOID NTAPI vcr_ptd_fls_cb(PVOID data)
{
    VCR_PTD *p = (VCR_PTD *)data;
    if (!p || p == &g_ptd_fallback) {
        return;
    }

    /* Return node to internal freelist instead of HeapFree so we never
       depend on heap FLS callback ordering on thread exit. */
    AcquireSRWLockExclusive(&g_ptd_lock);
    p->free_next = g_ptd_freelist;
    g_ptd_freelist = p;
    ReleaseSRWLockExclusive(&g_ptd_lock);
}

static void vcr_ensure_fls(void)
{
    if (g_vcr_fls != FLS_OUT_OF_INDEXES) {
        return;
    }

    AcquireSRWLockExclusive(&g_ptd_lock);

    if (g_vcr_fls == FLS_OUT_OF_INDEXES) {
        g_vcr_fls = FlsAlloc(vcr_ptd_fls_cb);
    }

    ReleaseSRWLockExclusive(&g_ptd_lock);
}

VCR_PTD *vcr_get_ptd(void)
{
    DWORD saved_err = GetLastError();
    vcr_ensure_fls();

    if (g_vcr_fls == FLS_OUT_OF_INDEXES) {
        SetLastError(saved_err);
        return &g_ptd_fallback;
    }

    VCR_PTD *p = (VCR_PTD *)FlsGetValue(g_vcr_fls);
    if (!p) {
        AcquireSRWLockExclusive(&g_ptd_lock);

        if (g_ptd_freelist) {
            p = g_ptd_freelist;
            g_ptd_freelist = p->free_next;
        }

        ReleaseSRWLockExclusive(&g_ptd_lock);

        if (!p) {
            p = (VCR_PTD *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(VCR_PTD));
        } else {
            memset(p, 0, sizeof(VCR_PTD));
        }

        if (p) {
            FlsSetValue(g_vcr_fls, p);
        } else {
            p = &g_ptd_fallback;
        }
    }

    SetLastError(saved_err);
    return p;
}

/* --------------------------------------------------- EH state accessors */

void *__cdecl __current_exception(void) { return (void *)&vcr_get_ptd()->cur_exc; }

void *__cdecl __current_exception_context(void) { return (void *)&vcr_get_ptd()->cur_ctx; }

int __cdecl __uncaught_exceptions(void) { return vcr_get_ptd()->uncaught_count; }

unsigned char __cdecl __uncaught_exception(void)
{
    return vcr_get_ptd()->uncaught_count > 0 ? 1 : 0;
}

int *__cdecl __processing_throw(void) { return &vcr_get_ptd()->processing_throw; }

void *__cdecl _set_se_translator(void *fn)
{
    VCR_PTD *ptd = vcr_get_ptd();
    void *prev = ptd->se_translator;
    ptd->se_translator = fn;
    return prev;
}

/* --------------------------------------------------- terminate & purecall */

typedef void(__cdecl *vcr_purecall_fn)(void);
typedef void(__cdecl *vcr_term_fn)(void);
static vcr_purecall_fn g_purecall_handler = NULL;

void __cdecl __std_terminate(void)
{
    HMODULE ucrt = GetModuleHandleA("ucrtbase.dll");
    if (ucrt) {
        vcr_term_fn fn = (vcr_term_fn)GetProcAddress(ucrt, "terminate");
        if (fn) {
            fn();
        }
    }

    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
}

vcr_purecall_fn __cdecl _set_purecall_handler(vcr_purecall_fn fn)
{
    return (vcr_purecall_fn)InterlockedExchangePointer((PVOID volatile *)&g_purecall_handler,
                                                       (PVOID)fn);
}

int __cdecl _purecall(void)
{
    vcr_purecall_fn fn = (vcr_purecall_fn)InterlockedCompareExchangePointer(
        (PVOID volatile *)&g_purecall_handler, NULL, NULL);
    if (fn) {
        fn();
    }

    __std_terminate();
    return 0;
}

/* --------------------------------------------------- longjmp */

void __cdecl vcr_longjmp(VCR_JUMP_BUFFER *jb, int val)
{
    if (val == 0) {
        val = 1;
    }

    if (jb->Frame == 0) {
        vcr_longjmp_direct(jb, val);
    }

    EXCEPTION_RECORD rec;
    memset(&rec, 0, sizeof(rec));
    rec.ExceptionCode = (DWORD)STATUS_LONGJUMP;
    rec.NumberParameters = 1;
    rec.ExceptionInformation[0] = (ULONG_PTR)jb;
    CONTEXT ctx;
    RtlUnwindEx((PVOID)jb->Frame, (PVOID)jb->Rip, &rec, (PVOID)(ULONG_PTR)(unsigned int)val, &ctx,
                NULL);
    /* Unreachable unless RtlUnwindEx failed without raising */
    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_INVALID_UNWIND_TARGET);
}

/* --------------------------------------------------- std::exception helpers */

typedef struct _VCR_STD_EXCEPTION_DATA {
    const char *_What;
    unsigned char _DoFree;
} VCR_STD_EXCEPTION_DATA;

void __cdecl __std_exception_copy(const VCR_STD_EXCEPTION_DATA *from, VCR_STD_EXCEPTION_DATA *to)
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

void __cdecl __std_exception_destroy(VCR_STD_EXCEPTION_DATA *data)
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

typedef struct _VCR_TYPE_INFO_DATA {
    const char *_UndecoratedName;
    char _DecoratedName[1];
} VCR_TYPE_INFO_DATA;

typedef struct _VCR_TYPE_INFO_NODE {
    void *_MemPtr;
    struct _VCR_TYPE_INFO_NODE *_Next;
} VCR_TYPE_INFO_NODE;

int __cdecl __std_type_info_compare(const VCR_TYPE_INFO_DATA *lhs, const VCR_TYPE_INFO_DATA *rhs)
{
    if (lhs == rhs) {
        return 0;
    }

    if (!lhs || !rhs) {
        return lhs ? 1 : -1;
    }

    /* Skip leading '.' in MSVC decorated type names (e.g. ".?AVFoo@@", ".H") */
    const char *ln = lhs->_DecoratedName[0] ? lhs->_DecoratedName + 1 : lhs->_DecoratedName;
    const char *rn = rhs->_DecoratedName[0] ? rhs->_DecoratedName + 1 : rhs->_DecoratedName;
    return vcr_strcmp(ln, rn);
}

size_t __cdecl __std_type_info_hash(const VCR_TYPE_INFO_DATA *rhs)
{
    /* FNV-1a 64-bit hash over decorated name skipping leading '.' */
    uint64_t h = 14695981039346656037ULL;

    if (!rhs) {
        return (size_t)h;
    }

    const unsigned char *p =
        (const unsigned char *)(rhs->_DecoratedName[0] ? rhs->_DecoratedName + 1
                                                       : rhs->_DecoratedName);
    while (*p) {
        h ^= (uint64_t)*p++;
        h *= 1099511628211ULL;
    }
    return (size_t)h;
}

const char *__cdecl __std_type_info_name(VCR_TYPE_INFO_DATA *data, VCR_TYPE_INFO_NODE *root)
{
    (void)root;

    if (!data) {
        return "";
    }

    if (data->_UndecoratedName) {
        return data->_UndecoratedName;
    }

    /* Return decorated name cleanly without external undecorator */
    return data->_DecoratedName;
}

void __cdecl __std_type_info_destroy_list(VCR_TYPE_INFO_NODE *root)
{
    if (!root) {
        return;
    }

    VCR_TYPE_INFO_NODE *cur = root->_Next;
    root->_Next = NULL;
    while (cur) {
        VCR_TYPE_INFO_NODE *next = cur->_Next;

        if (cur->_MemPtr) {
            HeapFree(GetProcessHeap(), 0, cur->_MemPtr);
        }

        HeapFree(GetProcessHeap(), 0, cur);
        cur = next;
    }
}

/* --------------------------------------------------- MSVC x64 RTTI structs */

typedef struct _VCR_RTTI_BASE_DESC {
    int32_t pTypeDescriptor; /* RVA -> VCR_TYPE_DESCRIPTOR */
    uint32_t numContainedBases;
    VCR_PMD where;
    uint32_t attributes;
    int32_t pClassDescriptor; /* RVA -> VCR_RTTI_CLASS_HIERARCHY */
} VCR_RTTI_BASE_DESC;

#define BCD_NOTVISIBLE          0x01u
#define BCD_AMBIGUOUS           0x02u
#define BCD_PRIVORPROTBASE      0x04u
#define BCD_PRIVORPROTINCOMPOBJ 0x08u
#define BCD_VBOFCONTOBJ         0x10u
#define BCD_NONPOLYMORPHIC      0x20u
#define BCD_HASPCHD             0x40u

typedef struct _VCR_RTTI_CLASS_HIERARCHY {
    uint32_t signature;
    uint32_t attributes; /* bit 0: multiple inheritance, bit 1: virtual inheritance */
    uint32_t numBaseClasses;
    int32_t pBaseClassArray; /* RVA -> int32_t[numBaseClasses] RVAs to VCR_RTTI_BASE_DESC */
} VCR_RTTI_CLASS_HIERARCHY;

typedef struct _VCR_RTTI_COMPLETE_LOCATOR {
    uint32_t signature;       /* 1 on x64 (RVA-based) */
    uint32_t offset;          /* offset of this vtable in complete class */
    uint32_t cdOffset;        /* constructor displacement offset */
    int32_t pTypeDescriptor;  /* RVA -> VCR_TYPE_DESCRIPTOR */
    int32_t pClassDescriptor; /* RVA -> VCR_RTTI_CLASS_HIERARCHY */
    int32_t pSelf;            /* RVA of this locator itself */
} VCR_RTTI_COMPLETE_LOCATOR;

/* --------------------------------------------------- Built-in bad_cast / bad_typeid objects */

typedef struct _VCR_STD_EXC_OBJ {
    const void *const *vtable;
    const char *what;
    unsigned char do_free;
    unsigned char pad[7];
} VCR_STD_EXC_OBJ;

typedef char vcr_std_exc_size_check[sizeof(VCR_STD_EXC_OBJ) == 24 ? 1 : -1];

static const char *__cdecl vcr_exc_what(const VCR_STD_EXC_OBJ *self)
{
    return (self && self->what) ? self->what : "Unknown exception";
}

static void __cdecl vcr_exc_dtor(VCR_STD_EXC_OBJ *self)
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

static void *__cdecl vcr_exc_scalar_dtor(VCR_STD_EXC_OBJ *self, unsigned int flags)
{
    vcr_exc_dtor(self);

    if ((flags & 1u) && self) {
        HeapFree(GetProcessHeap(), 0, self);
    }

    return self;
}

static void __cdecl vcr_exc_copy_ctor(VCR_STD_EXC_OBJ *dst, const VCR_STD_EXC_OBJ *src)
{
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
}

typedef struct _VCR_TD_STATIC {
    const void *pVFTable;
    void *spare;
    char name[32];
} VCR_TD_STATIC;

static VCR_TD_STATIC g_td_exception = {NULL, NULL, ".?AVexception@std@@"};
static VCR_TD_STATIC g_td_bad_cast = {NULL, NULL, ".?AVbad_cast@std@@"};
static VCR_TD_STATIC g_td_bad_typeid = {NULL, NULL, ".?AVbad_typeid@std@@"};

static VCR_RTTI_BASE_DESC g_bcd_exception;
static int32_t g_bca_exception[1];
static VCR_RTTI_CLASS_HIERARCHY g_chd_exception;

static VCR_RTTI_BASE_DESC g_bcd_bad_cast;
static int32_t g_bca_bad_cast[2];
static VCR_RTTI_CLASS_HIERARCHY g_chd_bad_cast;
static VCR_RTTI_COMPLETE_LOCATOR g_col_bad_cast;

static VCR_RTTI_BASE_DESC g_bcd_bad_typeid;
static int32_t g_bca_bad_typeid[2];
static VCR_RTTI_CLASS_HIERARCHY g_chd_bad_typeid;
static VCR_RTTI_COMPLETE_LOCATOR g_col_bad_typeid;

static const void *const g_vcr_bad_cast_vtable[3] = {
    (const void *)&g_col_bad_cast, /* locator slot at [-1] */
    (const void *)vcr_exc_scalar_dtor,
    (const void *)vcr_exc_what,
};

static const void *const g_vcr_bad_typeid_vtable[3] = {
    (const void *)&g_col_bad_typeid, /* locator slot at [-1] */
    (const void *)vcr_exc_scalar_dtor,
    (const void *)vcr_exc_what,
};

static VCR_CATCHABLE_TYPE g_ct_exception;
static VCR_CATCHABLE_TYPE g_ct_bad_cast;
static VCR_CATCHABLE_TYPE g_ct_bad_typeid;

typedef struct _VCR_CTA_2 {
    int32_t nCatchableTypes;
    int32_t arrayOfCatchableTypes[2];
} VCR_CTA_2;

static VCR_CTA_2 g_cta_bad_cast;
static VCR_CTA_2 g_cta_bad_typeid;
static VCR_THROW_INFO g_ti_bad_cast;
static VCR_THROW_INFO g_ti_bad_typeid;
static volatile LONG g_rtti_throws_init = 0;

static int32_t vcr_rva(const void *p)
{
    return (int32_t)((const char *)p - (const char *)&__ImageBase);
}

void vcr_init_rtti_throws(void)
{
    if (InterlockedCompareExchange(&g_rtti_throws_init, 1, 0) != 0) {
        while (InterlockedCompareExchange(&g_rtti_throws_init, 2, 2) != 2) {
            Sleep(0);
        }
        return;
    }

    /* RTTI hierarchy for std::exception, std::bad_cast, std::bad_typeid */
    g_bcd_exception.pTypeDescriptor = vcr_rva(&g_td_exception);
    g_bcd_exception.numContainedBases = 0;
    g_bcd_exception.where.mdisp = 0;
    g_bcd_exception.where.pdisp = -1;
    g_bcd_exception.where.vdisp = 0;
    g_bcd_exception.attributes = BCD_HASPCHD;
    g_bcd_exception.pClassDescriptor = vcr_rva(&g_chd_exception);
    g_bca_exception[0] = vcr_rva(&g_bcd_exception);
    g_chd_exception.signature = 0;
    g_chd_exception.attributes = 0;
    g_chd_exception.numBaseClasses = 1;
    g_chd_exception.pBaseClassArray = vcr_rva(g_bca_exception);

    g_bcd_bad_cast.pTypeDescriptor = vcr_rva(&g_td_bad_cast);
    g_bcd_bad_cast.numContainedBases = 1;
    g_bcd_bad_cast.where.mdisp = 0;
    g_bcd_bad_cast.where.pdisp = -1;
    g_bcd_bad_cast.where.vdisp = 0;
    g_bcd_bad_cast.attributes = BCD_HASPCHD;
    g_bcd_bad_cast.pClassDescriptor = vcr_rva(&g_chd_bad_cast);
    g_bca_bad_cast[0] = vcr_rva(&g_bcd_bad_cast);
    g_bca_bad_cast[1] = vcr_rva(&g_bcd_exception);
    g_chd_bad_cast.signature = 0;
    g_chd_bad_cast.attributes = 0;
    g_chd_bad_cast.numBaseClasses = 2;
    g_chd_bad_cast.pBaseClassArray = vcr_rva(g_bca_bad_cast);
    g_col_bad_cast.signature = 1;
    g_col_bad_cast.offset = 0;
    g_col_bad_cast.cdOffset = 0;
    g_col_bad_cast.pTypeDescriptor = vcr_rva(&g_td_bad_cast);
    g_col_bad_cast.pClassDescriptor = vcr_rva(&g_chd_bad_cast);
    g_col_bad_cast.pSelf = vcr_rva(&g_col_bad_cast);

    g_bcd_bad_typeid.pTypeDescriptor = vcr_rva(&g_td_bad_typeid);
    g_bcd_bad_typeid.numContainedBases = 1;
    g_bcd_bad_typeid.where.mdisp = 0;
    g_bcd_bad_typeid.where.pdisp = -1;
    g_bcd_bad_typeid.where.vdisp = 0;
    g_bcd_bad_typeid.attributes = BCD_HASPCHD;
    g_bcd_bad_typeid.pClassDescriptor = vcr_rva(&g_chd_bad_typeid);
    g_bca_bad_typeid[0] = vcr_rva(&g_bcd_bad_typeid);
    g_bca_bad_typeid[1] = vcr_rva(&g_bcd_exception);
    g_chd_bad_typeid.signature = 0;
    g_chd_bad_typeid.attributes = 0;
    g_chd_bad_typeid.numBaseClasses = 2;
    g_chd_bad_typeid.pBaseClassArray = vcr_rva(g_bca_bad_typeid);
    g_col_bad_typeid.signature = 1;
    g_col_bad_typeid.offset = 0;
    g_col_bad_typeid.cdOffset = 0;
    g_col_bad_typeid.pTypeDescriptor = vcr_rva(&g_td_bad_typeid);
    g_col_bad_typeid.pClassDescriptor = vcr_rva(&g_chd_bad_typeid);
    g_col_bad_typeid.pSelf = vcr_rva(&g_col_bad_typeid);

    g_ct_exception.properties = 0;
    g_ct_exception.pType = vcr_rva(&g_td_exception);
    g_ct_exception.thisDisplacement.mdisp = 0;
    g_ct_exception.thisDisplacement.pdisp = -1;
    g_ct_exception.thisDisplacement.vdisp = 0;
    g_ct_exception.sizeOrOffset = sizeof(VCR_STD_EXC_OBJ);
    g_ct_exception.copyFunction = vcr_rva((const void *)vcr_exc_copy_ctor);

    g_ct_bad_cast = g_ct_exception;
    g_ct_bad_cast.pType = vcr_rva(&g_td_bad_cast);

    g_ct_bad_typeid = g_ct_exception;
    g_ct_bad_typeid.pType = vcr_rva(&g_td_bad_typeid);

    g_cta_bad_cast.nCatchableTypes = 2;
    g_cta_bad_cast.arrayOfCatchableTypes[0] = vcr_rva(&g_ct_bad_cast);
    g_cta_bad_cast.arrayOfCatchableTypes[1] = vcr_rva(&g_ct_exception);

    g_cta_bad_typeid.nCatchableTypes = 2;
    g_cta_bad_typeid.arrayOfCatchableTypes[0] = vcr_rva(&g_ct_bad_typeid);
    g_cta_bad_typeid.arrayOfCatchableTypes[1] = vcr_rva(&g_ct_exception);

    g_ti_bad_cast.attributes = 0;
    g_ti_bad_cast.pmfnUnwind = vcr_rva((const void *)vcr_exc_dtor);
    g_ti_bad_cast.pForwardCompat = 0;
    g_ti_bad_cast.pCatchableTypeArray = vcr_rva(&g_cta_bad_cast);

    g_ti_bad_typeid.attributes = 0;
    g_ti_bad_typeid.pmfnUnwind = vcr_rva((const void *)vcr_exc_dtor);
    g_ti_bad_typeid.pForwardCompat = 0;
    g_ti_bad_typeid.pCatchableTypeArray = vcr_rva(&g_cta_bad_typeid);

    InterlockedExchange(&g_rtti_throws_init, 2);
}

static void vcr_throw_bad_cast(void)
{
    vcr_init_rtti_throws();
    VCR_STD_EXC_OBJ obj;
    obj.vtable = &g_vcr_bad_cast_vtable[1];
    obj.what = "Bad dynamic_cast!";
    obj.do_free = 0;
    _CxxThrowException(&obj, &g_ti_bad_cast);
}

static void vcr_throw_bad_typeid(void)
{
    vcr_init_rtti_throws();
    VCR_STD_EXC_OBJ obj;
    obj.vtable = &g_vcr_bad_typeid_vtable[1];
    obj.what = "Attempted a typeid of nullptr pointer!";
    obj.do_free = 0;
    _CxxThrowException(&obj, &g_ti_bad_typeid);
}

/* --------------------------------------------------- MSVC x64 RTTI */

static const VCR_RTTI_COMPLETE_LOCATOR *rtti_get_locator(const void *obj, const char **out_base)
{
    const void *const *vtable = *(const void *const *const *)obj;

    const VCR_RTTI_COMPLETE_LOCATOR *loc = (const VCR_RTTI_COMPLETE_LOCATOR *)vtable[-1];
    if (!loc) {
        return NULL;
    }

    if (loc->signature == 1) {
        *out_base = (const char *)loc - loc->pSelf;
    } else {
        PVOID mod = NULL;
        RtlPcToFileHeader((PVOID)loc, &mod);
        *out_base = (const char *)mod;
    }

    return loc;
}

static char *rtti_complete_object(const void *obj, const VCR_RTTI_COMPLETE_LOCATOR *loc)
{
    char *p = (char *)obj - loc->offset;

    if (loc->cdOffset) {
        int32_t disp = *(const int32_t *)((const char *)obj - loc->cdOffset);
        p -= disp;
    }

    return p;
}

static int rtti_td_equal(const VCR_TYPE_DESCRIPTOR *a, const VCR_TYPE_DESCRIPTOR *b)
{
    if (a == b) {
        return 1;
    }

    if (!a || !b) {
        return 0;
    }

    return vcr_strcmp(a->name, b->name) == 0;
}

static ptrdiff_t rtti_pmd_offset(const char *complete_obj, const VCR_PMD *pmd)
{
    ptrdiff_t off = (ptrdiff_t)pmd->mdisp;

    if (pmd->pdisp >= 0) {
        const char *vbptr = *(const char *const *)(complete_obj + pmd->pdisp);
        int32_t vboff = *(const int32_t *)(vbptr + pmd->vdisp);
        off += (ptrdiff_t)pmd->pdisp + (ptrdiff_t)vboff;
    }

    return off;
}

void *__cdecl __RTCastToVoid(void *inptr)
{
    if (!inptr) {
        return NULL;
    }

    const char *base = NULL;

    const VCR_RTTI_COMPLETE_LOCATOR *loc = rtti_get_locator(inptr, &base);
    if (!loc) {
        return NULL;
    }

    return rtti_complete_object(inptr, loc);
}

void *__cdecl __RTtypeid(void *inptr)
{
    if (!inptr) {
        vcr_throw_bad_typeid();
        return NULL;
    }

    const char *base = NULL;

    const VCR_RTTI_COMPLETE_LOCATOR *loc = rtti_get_locator(inptr, &base);
    if (!loc || !base) {
        vcr_throw_bad_typeid();
        return NULL;
    }

    return (void *)(base + loc->pTypeDescriptor);
}

/* Returns 1 if (target_td, target_ptr) is a public base of (owner_obj, owner_chd). */
static int rtti_find_public_base(const char *base, const char *owner_obj,
                                 const VCR_RTTI_CLASS_HIERARCHY *owner_chd,
                                 const VCR_TYPE_DESCRIPTOR *target_td, const char *target_ptr)
{
    if (!owner_chd) {
        return 0;
    }

    const int32_t *bca = (const int32_t *)(base + owner_chd->pBaseClassArray);
    uint32_t nbases = owner_chd->numBaseClasses;
    for (uint32_t i = 0; i < nbases; i++) {
        const VCR_RTTI_BASE_DESC *bcd = (const VCR_RTTI_BASE_DESC *)(base + bca[i]);
        if (bcd->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE | BCD_PRIVORPROTINCOMPOBJ)) {
            continue;
        }

        const VCR_TYPE_DESCRIPTOR *td = (const VCR_TYPE_DESCRIPTOR *)(base + bcd->pTypeDescriptor);
        if (rtti_td_equal(td, target_td) &&
            owner_obj + rtti_pmd_offset(owner_obj, &bcd->where) == target_ptr) {
            return 1;
        }
    }
    return 0;
}

void *__cdecl __RTDynamicCast(void *inptr, long VfDelta, void *SrcType, void *TargetType,
                              int isReference)
{
    if (!inptr) {
        return NULL;
    }

    const VCR_TYPE_DESCRIPTOR *src_td = (const VCR_TYPE_DESCRIPTOR *)SrcType;
    const VCR_TYPE_DESCRIPTOR *dst_td = (const VCR_TYPE_DESCRIPTOR *)TargetType;
    const char *base = NULL;

    const VCR_RTTI_COMPLETE_LOCATOR *loc = rtti_get_locator(inptr, &base);
    if (!loc || !base) {
        if (isReference) {
            vcr_throw_bad_cast();
        }

        return NULL;
    }

    char *complete = rtti_complete_object(inptr, loc);
    const char *src_ptr = (const char *)inptr - VfDelta;
    ptrdiff_t in_off = src_ptr - complete;

    const VCR_TYPE_DESCRIPTOR *comp_td = (const VCR_TYPE_DESCRIPTOR *)(base + loc->pTypeDescriptor);
    const VCR_RTTI_CLASS_HIERARCHY *chd =
        (const VCR_RTTI_CLASS_HIERARCHY *)(base + loc->pClassDescriptor);
    const int32_t *bca = (const int32_t *)(base + chd->pBaseClassArray);
    uint32_t nbases = chd->numBaseClasses;

    /* Fast path: target is the complete object type itself.
       Requires (src_td, in_off) to be a public base of complete (or complete itself). */
    if (rtti_td_equal(comp_td, dst_td)) {
        if (rtti_find_public_base(base, complete, chd, src_td, src_ptr)) {
            return complete;
        }

        if (isReference) {
            vcr_throw_bad_cast();
        }

        return NULL;
    }

    /* 1. Single inheritance fast path (attributes == 0): linear chain C -> B1 -> ... -> Root.
       Allow upcast/downcast only when access is public relative to the cast. */
    if ((chd->attributes & 3u) == 0) {
        uint32_t src_idx = nbases;
        uint32_t dst_idx = nbases;
        for (uint32_t i = 0; i < nbases; i++) {
            const VCR_RTTI_BASE_DESC *bcd = (const VCR_RTTI_BASE_DESC *)(base + bca[i]);

            const VCR_TYPE_DESCRIPTOR *td =
                (const VCR_TYPE_DESCRIPTOR *)(base + bcd->pTypeDescriptor);
            if (src_idx == nbases && rtti_td_equal(td, src_td) &&
                rtti_pmd_offset(complete, &bcd->where) == in_off) {
                src_idx = i;
            }

            if (dst_idx == nbases && rtti_td_equal(td, dst_td)) {
                dst_idx = i;
            }
        }

        if (src_idx < nbases && dst_idx < nbases) {
            const VCR_RTTI_BASE_DESC *dst_bcd = (const VCR_RTTI_BASE_DESC *)(base + bca[dst_idx]);
            char *dst_obj = complete + rtti_pmd_offset(complete, &dst_bcd->where);

            if (dst_idx == src_idx) {
                return dst_obj;
            } else if (dst_idx > src_idx) {
                /* Upcast: dst must be a public base of src */
                const VCR_RTTI_BASE_DESC *src_bcd =
                    (const VCR_RTTI_BASE_DESC *)(base + bca[src_idx]);
                int ok = 1;

                if ((src_bcd->attributes & BCD_HASPCHD) && src_bcd->pClassDescriptor) {
                    const VCR_RTTI_CLASS_HIERARCHY *src_chd =
                        (const VCR_RTTI_CLASS_HIERARCHY *)(base + src_bcd->pClassDescriptor);
                    ok = rtti_find_public_base(base, src_ptr, src_chd, dst_td, dst_obj);
                } else {
                    for (uint32_t k = src_idx + 1; k <= dst_idx; k++) {
                        const VCR_RTTI_BASE_DESC *step =
                            (const VCR_RTTI_BASE_DESC *)(base + bca[k]);
                        if (step->attributes & BCD_PRIVORPROTBASE) {
                            ok = 0;
                            break;
                        }
                    }
                }

                if (ok) {
                    return dst_obj;
                }
            } else {
                /* Downcast (dst_idx < src_idx): src must be a public base of dst */
                int ok = 1;

                if ((dst_bcd->attributes & BCD_HASPCHD) && dst_bcd->pClassDescriptor) {
                    const VCR_RTTI_CLASS_HIERARCHY *dst_chd =
                        (const VCR_RTTI_CLASS_HIERARCHY *)(base + dst_bcd->pClassDescriptor);
                    ok = rtti_find_public_base(base, dst_obj, dst_chd, src_td, src_ptr);
                } else {
                    for (uint32_t k = dst_idx + 1; k <= src_idx; k++) {
                        const VCR_RTTI_BASE_DESC *step =
                            (const VCR_RTTI_BASE_DESC *)(base + bca[k]);
                        if (step->attributes & BCD_PRIVORPROTBASE) {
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
            vcr_throw_bad_cast();
        }

        return NULL;
    }

    /* 2. Multiple / virtual inheritance:
       (a) upcast/same within the specific (src_td, in_off) subobject,
       (b) downcast to a dst_td that publicly derives from (src_td, in_off),
       (c) crosscast across complete object (only if src is a public base of complete). */
    char *found = NULL;
    int ambiguous = 0;

    /* (a) Check if dst_td is an unambiguous public base of the specific src_td subobject */
    for (uint32_t i = 0; i < nbases; i++) {
        const VCR_RTTI_BASE_DESC *bcd = (const VCR_RTTI_BASE_DESC *)(base + bca[i]);

        const VCR_TYPE_DESCRIPTOR *td = (const VCR_TYPE_DESCRIPTOR *)(base + bcd->pTypeDescriptor);
        if (rtti_td_equal(td, src_td) && rtti_pmd_offset(complete, &bcd->where) == in_off) {
            if ((bcd->attributes & BCD_HASPCHD) && bcd->pClassDescriptor) {
                const VCR_RTTI_CLASS_HIERARCHY *src_chd =
                    (const VCR_RTTI_CLASS_HIERARCHY *)(base + bcd->pClassDescriptor);
                const int32_t *src_bca = (const int32_t *)(base + src_chd->pBaseClassArray);
                for (uint32_t j = 0; j < src_chd->numBaseClasses; j++) {
                    const VCR_RTTI_BASE_DESC *sub = (const VCR_RTTI_BASE_DESC *)(base + src_bca[j]);
                    if (sub->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE |
                                           BCD_PRIVORPROTINCOMPOBJ | BCD_AMBIGUOUS)) {
                        continue;
                    }

                    const VCR_TYPE_DESCRIPTOR *sub_td =
                        (const VCR_TYPE_DESCRIPTOR *)(base + sub->pTypeDescriptor);
                    if (rtti_td_equal(sub_td, dst_td)) {
                        char *cand = (char *)src_ptr + rtti_pmd_offset(src_ptr, &sub->where);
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
                    const VCR_RTTI_BASE_DESC *sub = (const VCR_RTTI_BASE_DESC *)(base + bca[j]);
                    if (sub->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE)) {
                        continue;
                    }

                    const VCR_TYPE_DESCRIPTOR *sub_td =
                        (const VCR_TYPE_DESCRIPTOR *)(base + sub->pTypeDescriptor);
                    if (rtti_td_equal(sub_td, dst_td)) {
                        char *cand = complete + rtti_pmd_offset(complete, &sub->where);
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
                    vcr_throw_bad_cast();
                }

                return NULL;
            }

            break;
        }
    }

    /* (b) Downcast: find a unique dst_td subobject that publicly contains (src_td, in_off).
       Do NOT reject dst_td solely for BCD_PRIVORPROTINCOMPOBJ (complete may privately inherit dst).
     */
    found = NULL;
    ambiguous = 0;
    for (uint32_t i = 0; i < nbases; i++) {
        const VCR_RTTI_BASE_DESC *bcd = (const VCR_RTTI_BASE_DESC *)(base + bca[i]);

        const VCR_TYPE_DESCRIPTOR *td = (const VCR_TYPE_DESCRIPTOR *)(base + bcd->pTypeDescriptor);
        if (!rtti_td_equal(td, dst_td)) {
            continue;
        }

        char *cand = complete + rtti_pmd_offset(complete, &bcd->where);
        int matched = 0;

        if ((bcd->attributes & BCD_HASPCHD) && bcd->pClassDescriptor) {
            const VCR_RTTI_CLASS_HIERARCHY *dst_chd =
                (const VCR_RTTI_CLASS_HIERARCHY *)(base + bcd->pClassDescriptor);
            matched = rtti_find_public_base(base, cand, dst_chd, src_td, src_ptr);
        } else {
            uint32_t end = i + bcd->numContainedBases;
            if (end >= nbases) {
                end = nbases - 1;
            }

            for (uint32_t j = i; j <= end; j++) {
                const VCR_RTTI_BASE_DESC *sub = (const VCR_RTTI_BASE_DESC *)(base + bca[j]);
                if (sub->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE)) {
                    continue;
                }

                const VCR_TYPE_DESCRIPTOR *sub_td =
                    (const VCR_TYPE_DESCRIPTOR *)(base + sub->pTypeDescriptor);
                if (rtti_td_equal(sub_td, src_td) &&
                    rtti_pmd_offset(complete, &sub->where) == in_off) {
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
            vcr_throw_bad_cast();
        }

        return NULL;
    }

    /* (c) Crosscast: requires (src_td, in_off) to be a public base of complete AND
       dst_td to be an unambiguous public base of complete. */
    if (rtti_find_public_base(base, complete, chd, src_td, src_ptr)) {
        found = NULL;
        ambiguous = 0;
        for (uint32_t i = 0; i < nbases; i++) {
            const VCR_RTTI_BASE_DESC *bcd = (const VCR_RTTI_BASE_DESC *)(base + bca[i]);
            if (bcd->attributes &
                (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE | BCD_PRIVORPROTINCOMPOBJ | BCD_AMBIGUOUS)) {
                continue;
            }

            const VCR_TYPE_DESCRIPTOR *td =
                (const VCR_TYPE_DESCRIPTOR *)(base + bcd->pTypeDescriptor);
            if (rtti_td_equal(td, dst_td)) {
                char *cand = complete + rtti_pmd_offset(complete, &bcd->where);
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
        vcr_throw_bad_cast();
    }

    return NULL;
}

/* --------------------------------------------------- DllMain */

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;
    (void)reserved;

    if (reason == DLL_PROCESS_ATTACH) {
        vcr_ensure_fls();
        vcr_init_rtti_throws();
    }

    return TRUE;
}

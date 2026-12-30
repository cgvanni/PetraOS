/* ntdll.c -- x64 unwinding and exception dispatch.
 */
#include "ntdll_int.h"

__declspec(noreturn) void ntdll_restore_regs(PCONTEXT ContextRecord);
__declspec(noreturn) void ntdll_consolidate(PCONTEXT ctx, PEXCEPTION_RECORD rec, PVOID cb);
EXCEPTION_DISPOSITION ntdll_call_unwind_handler(PEXCEPTION_RECORD ExceptionRecord,
                                                PVOID EstablisherFrame, PCONTEXT ContextRecord,
                                                PDISPATCHER_CONTEXT DispatcherContext,
                                                PEXCEPTION_ROUTINE Handler);
VOID NTAPI RtlRaiseException(PEXCEPTION_RECORD ExceptionRecord);

/* Language handler for ntdll_call_unwind_handler: detects collided unwinds. */
EXCEPTION_DISPOSITION __cdecl ntdll_unwind_collided_handler(PEXCEPTION_RECORD ExceptionRecord,
                                                            PVOID EstablisherFrame,
                                                            PCONTEXT ContextRecord,
                                                            PDISPATCHER_CONTEXT DispatcherContext)
{
    (void)ContextRecord;

    if (ExceptionRecord->ExceptionFlags & EXCEPTION_UNWIND) {
        PDISPATCHER_CONTEXT saved = *(PDISPATCHER_CONTEXT *)((BYTE *)EstablisherFrame + 32);
        if (saved && DispatcherContext) {
            DispatcherContext->ControlPc = saved->ControlPc;
            DispatcherContext->ImageBase = saved->ImageBase;
            DispatcherContext->FunctionEntry = saved->FunctionEntry;
            DispatcherContext->EstablisherFrame = saved->EstablisherFrame;
            DispatcherContext->ContextRecord = saved->ContextRecord;
            DispatcherContext->LanguageHandler = saved->LanguageHandler;
            DispatcherContext->HandlerData = saved->HandlerData;
            DispatcherContext->HistoryTable = saved->HistoryTable;
            DispatcherContext->ScopeIndex = saved->ScopeIndex;
            return ExceptionCollidedUnwind;
        }
    }

    return ExceptionContinueSearch;
}

/* Undocumented / WDK unwind structures */
typedef union _UNWIND_CODE {
    struct {
        BYTE CodeOffset;
        BYTE UnwindOp : 4;
        BYTE OpInfo : 4;
    };
    USHORT FrameOffset;
} UNWIND_CODE;

typedef struct _UNWIND_INFO {
    BYTE Version : 3;
    BYTE Flags : 5;
    BYTE SizeOfProlog;
    BYTE CountOfCodes;
    BYTE FrameRegister : 4;
    BYTE FrameOffset : 4;
    UNWIND_CODE UnwindCode[1];
} UNWIND_INFO;

#define UWOP_PUSH_NONVOL     0
#define UWOP_ALLOC_LARGE     1
#define UWOP_ALLOC_SMALL     2
#define UWOP_SET_FPREG       3
#define UWOP_SAVE_NONVOL     4
#define UWOP_SAVE_NONVOL_FAR 5
#define UWOP_SPARE_CODE      7
#define UWOP_SAVE_XMM128     8
#define UWOP_SAVE_XMM128_FAR 9
#define UWOP_PUSH_MACHFRAME  10
#define UNW_FLAG_EHANDLER    0x1
#define UNW_FLAG_UHANDLER    0x2
#define UNW_FLAG_CHAININFO   0x4

#define EXCEPTION_UNWINDING_F   0x02
#define EXCEPTION_EXIT_UNWIND_F 0x04
#define EXCEPTION_TARGET_UNW_F  0x20

/* MSVC x64 _JUMP_BUFFER layout (from <setjmp.h>). */
typedef struct _PETRA_JUMP_BUFFER {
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
    ULONG MxCsr;
    USHORT FpCsr;
    USHORT Spare;
    M128A Xmm6;
    M128A Xmm7;
    M128A Xmm8;
    M128A Xmm9;
    M128A Xmm10;
    M128A Xmm11;
    M128A Xmm12;
    M128A Xmm13;
    M128A Xmm14;
    M128A Xmm15;
} PETRA_JUMP_BUFFER;

/* --------------------------------------------------- dynamic JIT function tables */
#define DYN_FT_ARRAY    1
#define DYN_FT_CALLBACK 2
#define DYN_FT_GROWABLE 3

typedef struct _DYN_FUNC_TABLE {
    struct _DYN_FUNC_TABLE *next;
    int kind;
    int sorted;
    DWORD64 base;
    DWORD64 range_end;
    DWORD64 table_id;
    PRUNTIME_FUNCTION table;
    DWORD count;
    DWORD max_count;
    PGET_RUNTIME_FUNCTION_CALLBACK callback;
    PVOID context;
} DYN_FUNC_TABLE;

static SRWLOCK g_dyn_ft_lock = SRWLOCK_INIT;
static DYN_FUNC_TABLE *g_dyn_ft_head = NULL;

static int rf_table_is_sorted(const RUNTIME_FUNCTION *tbl, DWORD count)
{
    for (DWORD i = 1; i < count; i++) {
        if (tbl[i].BeginAddress < tbl[i - 1].BeginAddress) {
            return 0;
        }
    }
    return 1;
}

static PRUNTIME_FUNCTION rf_search(PRUNTIME_FUNCTION tbl, DWORD count, int sorted, DWORD rel,
                                   DWORD64 base)
{
    PRUNTIME_FUNCTION rf = NULL;

    if (sorted && count > 8) {
        DWORD lo = 0, hi = count;
        while (lo < hi) {
            DWORD mid = lo + (hi - lo) / 2;
            if (rel < tbl[mid].BeginAddress) {
                hi = mid;
            } else if (rel >= tbl[mid].EndAddress) {
                lo = mid + 1;
            } else {
                rf = &tbl[mid];
                break;
            }
        }
    } else {
        for (DWORD i = 0; i < count; i++) {
            if (rel >= tbl[i].BeginAddress && rel < tbl[i].EndAddress) {
                rf = &tbl[i];
                break;
            }
        }
    }

    if (rf) {
        for (int depth = 0; depth < 32 && (rf->UnwindData & RUNTIME_FUNCTION_INDIRECT); depth++) {
            rf = (PRUNTIME_FUNCTION)(base + (rf->UnwindData & ~(DWORD)RUNTIME_FUNCTION_INDIRECT));
        }
    }

    return rf;
}

BOOLEAN __cdecl RtlAddFunctionTable(PRUNTIME_FUNCTION FunctionTable, DWORD EntryCount,
                                    DWORD64 BaseAddress)
{
    if (!FunctionTable || !EntryCount) {
        return FALSE;
    }

    DYN_FUNC_TABLE *node =
        (DYN_FUNC_TABLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(DYN_FUNC_TABLE));
    if (!node) {
        return FALSE;
    }

    DWORD64 lo = ~0ULL, hi = 0;
    for (DWORD i = 0; i < EntryCount; i++) {
        DWORD64 b = BaseAddress + FunctionTable[i].BeginAddress;
        DWORD64 e = BaseAddress + FunctionTable[i].EndAddress;

        if (b < lo) {
            lo = b;
        }

        if (e > hi) {
            hi = e;
        }
    }

    node->kind = DYN_FT_ARRAY;
    node->sorted = rf_table_is_sorted(FunctionTable, EntryCount);
    node->base = BaseAddress;
    node->table_id = lo; /* reuse table_id as min_addr for fast range check */
    node->range_end = hi;
    node->table = FunctionTable;
    node->count = EntryCount;
    node->max_count = EntryCount;

    AcquireSRWLockExclusive(&g_dyn_ft_lock);
    node->next = g_dyn_ft_head;
    g_dyn_ft_head = node;
    ReleaseSRWLockExclusive(&g_dyn_ft_lock);
    return TRUE;
}

BOOLEAN __cdecl RtlDeleteFunctionTable(PRUNTIME_FUNCTION FunctionTable)
{
    if (!FunctionTable) {
        return FALSE;
    }

    DWORD64 key = (DWORD64)(ULONG_PTR)FunctionTable;
    DYN_FUNC_TABLE *found = NULL;

    AcquireSRWLockExclusive(&g_dyn_ft_lock);
    DYN_FUNC_TABLE **pp = &g_dyn_ft_head;
    while (*pp) {
        DYN_FUNC_TABLE *cur = *pp;
        if ((cur->kind == DYN_FT_ARRAY && cur->table == FunctionTable) ||
            (cur->kind == DYN_FT_CALLBACK && cur->table_id == key)) {
            *pp = cur->next;
            found = cur;
            break;
        }

        pp = &cur->next;
    }
    ReleaseSRWLockExclusive(&g_dyn_ft_lock);

    if (!found) {
        return FALSE;
    }

    HeapFree(GetProcessHeap(), 0, found);
    return TRUE;
}

BOOLEAN __cdecl RtlInstallFunctionTableCallback(DWORD64 TableIdentifier, DWORD64 BaseAddress,
                                                DWORD Length,
                                                PGET_RUNTIME_FUNCTION_CALLBACK Callback,
                                                PVOID Context, PCWSTR OutOfProcessCallbackDll)
{
    (void)OutOfProcessCallbackDll;

    if (!TableIdentifier || !Callback || !Length) {
        return FALSE;
    }

    DYN_FUNC_TABLE *node =
        (DYN_FUNC_TABLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(DYN_FUNC_TABLE));
    if (!node) {
        return FALSE;
    }

    node->kind = DYN_FT_CALLBACK;
    node->base = BaseAddress;
    node->range_end = BaseAddress + (DWORD64)Length;
    node->table_id = TableIdentifier;
    node->callback = Callback;
    node->context = Context;

    AcquireSRWLockExclusive(&g_dyn_ft_lock);
    node->next = g_dyn_ft_head;
    g_dyn_ft_head = node;
    ReleaseSRWLockExclusive(&g_dyn_ft_lock);
    return TRUE;
}

DWORD NTAPI RtlAddGrowableFunctionTable(PVOID *DynamicTable, PRUNTIME_FUNCTION FunctionTable,
                                        DWORD EntryCount, DWORD MaximumEntryCount,
                                        ULONG_PTR RangeBase, ULONG_PTR RangeEnd)
{
    if (!DynamicTable || !FunctionTable || EntryCount > MaximumEntryCount ||
        RangeBase >= RangeEnd) {
        return (DWORD)STATUS_INVALID_PARAMETER;
    }

    *DynamicTable = NULL;

    DYN_FUNC_TABLE *node =
        (DYN_FUNC_TABLE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(DYN_FUNC_TABLE));
    if (!node) {
        return (DWORD)STATUS_NO_MEMORY;
    }

    node->kind = DYN_FT_GROWABLE;
    node->sorted = rf_table_is_sorted(FunctionTable, EntryCount);
    node->base = (DWORD64)RangeBase;
    node->range_end = (DWORD64)RangeEnd;
    node->table = FunctionTable;
    node->count = EntryCount;
    node->max_count = MaximumEntryCount;

    AcquireSRWLockExclusive(&g_dyn_ft_lock);
    node->next = g_dyn_ft_head;
    g_dyn_ft_head = node;
    ReleaseSRWLockExclusive(&g_dyn_ft_lock);

    *DynamicTable = node;
    return (DWORD)STATUS_SUCCESS;
}

VOID NTAPI RtlGrowFunctionTable(PVOID DynamicTable, DWORD NewEntryCount)
{
    if (!DynamicTable) {
        return;
    }

    AcquireSRWLockExclusive(&g_dyn_ft_lock);
    for (DYN_FUNC_TABLE *cur = g_dyn_ft_head; cur; cur = cur->next) {
        if (cur == (DYN_FUNC_TABLE *)DynamicTable && cur->kind == DYN_FT_GROWABLE) {
            if (NewEntryCount > cur->max_count) {
                NewEntryCount = cur->max_count;
            }

            cur->count = NewEntryCount;
            cur->sorted = rf_table_is_sorted(cur->table, NewEntryCount);
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_dyn_ft_lock);
}

VOID NTAPI RtlDeleteGrowableFunctionTable(PVOID DynamicTable)
{
    if (!DynamicTable) {
        return;
    }

    DYN_FUNC_TABLE *found = NULL;

    AcquireSRWLockExclusive(&g_dyn_ft_lock);
    DYN_FUNC_TABLE **pp = &g_dyn_ft_head;
    while (*pp) {
        if (*pp == (DYN_FUNC_TABLE *)DynamicTable && (*pp)->kind == DYN_FT_GROWABLE) {
            found = *pp;
            *pp = found->next;
            break;
        }

        pp = &(*pp)->next;
    }
    ReleaseSRWLockExclusive(&g_dyn_ft_lock);

    if (found) {
        HeapFree(GetProcessHeap(), 0, found);
    }
}

static PRUNTIME_FUNCTION lookup_dynamic_function_entry(DWORD64 ControlPc, PDWORD64 ImageBase)
{
    typedef struct _CB_MATCH {
        PGET_RUNTIME_FUNCTION_CALLBACK fn;
        PVOID ctx;
        DWORD64 base;
    } CB_MATCH;
    CB_MATCH cbs[8];
    int ncbs = 0;

    AcquireSRWLockShared(&g_dyn_ft_lock);
    for (DYN_FUNC_TABLE *cur = g_dyn_ft_head; cur; cur = cur->next) {
        if (cur->kind == DYN_FT_ARRAY) {
            if (ControlPc >= cur->table_id && ControlPc < cur->range_end &&
                ControlPc >= cur->base && (ControlPc - cur->base) <= 0xFFFFFFFFULL) {
                PRUNTIME_FUNCTION rf = rf_search(cur->table, cur->count, cur->sorted,
                                                 (DWORD)(ControlPc - cur->base), cur->base);
                if (rf) {
                    DWORD64 base = cur->base;
                    ReleaseSRWLockShared(&g_dyn_ft_lock);

                    if (ImageBase) {
                        *ImageBase = base;
                    }

                    return rf;
                }
            }
        } else if (cur->kind == DYN_FT_GROWABLE) {
            if (cur->count > 0 && ControlPc >= cur->base && ControlPc < cur->range_end &&
                (ControlPc - cur->base) <= 0xFFFFFFFFULL) {
                PRUNTIME_FUNCTION rf = rf_search(cur->table, cur->count, cur->sorted,
                                                 (DWORD)(ControlPc - cur->base), cur->base);
                if (rf) {
                    DWORD64 base = cur->base;
                    ReleaseSRWLockShared(&g_dyn_ft_lock);

                    if (ImageBase) {
                        *ImageBase = base;
                    }

                    return rf;
                }
            }
        } else if (cur->kind == DYN_FT_CALLBACK) {
            if (ControlPc >= cur->base && ControlPc < cur->range_end && ncbs < 8) {
                cbs[ncbs].fn = cur->callback;
                cbs[ncbs].ctx = cur->context;
                cbs[ncbs].base = cur->base;
                ncbs++;
            }
        }
    }
    ReleaseSRWLockShared(&g_dyn_ft_lock);

    for (int i = 0; i < ncbs; i++) {
        PRUNTIME_FUNCTION rf = cbs[i].fn(ControlPc, cbs[i].ctx);
        if (rf) {
            for (int depth = 0; depth < 32 && (rf->UnwindData & RUNTIME_FUNCTION_INDIRECT);
                 depth++) {
                rf = (PRUNTIME_FUNCTION)(cbs[i].base +
                                         (rf->UnwindData & ~(DWORD)RUNTIME_FUNCTION_INDIRECT));
            }

            if (ImageBase) {
                *ImageBase = cbs[i].base;
            }

            return rf;
        }
    }
    return NULL;
}

/* --------------------------------------------------- module & .pdata */
#define MAX_MOD_CACHE 128

typedef struct _MOD_CACHE_ENTRY {
    ULONG64 base;
    ULONG64 end;
    PRUNTIME_FUNCTION pdata;
    DWORD nrf;
} MOD_CACHE_ENTRY;

static SRWLOCK g_mod_cache_lock = SRWLOCK_INIT;
static MOD_CACHE_ENTRY g_mod_cache[MAX_MOD_CACHE];
static LONG g_nmod_cache = 0;

static int mod_cache_find(ULONG64 pc, MOD_CACHE_ENTRY *out)
{
    int found = 0;
    AcquireSRWLockShared(&g_mod_cache_lock);
    LONG n = g_nmod_cache;
    for (LONG i = 0; i < n; i++) {
        if (pc >= g_mod_cache[i].base && pc < g_mod_cache[i].end) {
            if (out) {
                *out = g_mod_cache[i];
            }

            found = 1;
            break;
        }
    }
    ReleaseSRWLockShared(&g_mod_cache_lock);
    return found;
}

static void mod_cache_insert(ULONG64 base, MOD_CACHE_ENTRY *out)
{
    MOD_CACHE_ENTRY e = {0, 0, NULL, 0};

    if (base >= X64_MODH_BASE) {
        if (out) {
            *out = e;
        }

        return;
    }

    const BYTE *img = (const BYTE *)base;
    if (img[0] != 'M' || img[1] != 'Z') {
        if (out) {
            *out = e;
        }

        return;
    }

    DWORD lfa = *(const DWORD *)(img + 0x3C);

    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(img + lfa);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        if (out) {
            *out = e;
        }

        return;
    }

    e.base = base;
    e.end = base + nt->OptionalHeader.SizeOfImage;

    if (nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
        DWORD rva =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress;

        DWORD sz = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size;
        if (rva && sz >= sizeof(RUNTIME_FUNCTION)) {
            e.pdata = (PRUNTIME_FUNCTION)(img + rva);
            e.nrf = sz / sizeof(RUNTIME_FUNCTION);
        }
    }

    AcquireSRWLockExclusive(&g_mod_cache_lock);
    int exists = 0;
    for (LONG i = 0; i < g_nmod_cache; i++) {
        if (g_mod_cache[i].base == base) {
            exists = 1;
            break;
        }
    }

    if (!exists && g_nmod_cache < MAX_MOD_CACHE) {
        g_mod_cache[g_nmod_cache++] = e;
    }

    ReleaseSRWLockExclusive(&g_mod_cache_lock);

    if (out) {
        *out = e;
    }
}

PVOID NTAPI RtlPcToFileHeader(PVOID PcValue, PVOID *BaseOfImage)
{
    MOD_CACHE_ENTRY e;

    if (mod_cache_find((ULONG64)PcValue, &e)) {
        if (BaseOfImage) {
            *BaseOfImage = (PVOID)e.base;
        }

        return (PVOID)e.base;
    }

    HMODULE mod = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)PcValue, &mod)) {
        mod = NULL;
    }

    if (mod) {
        mod_cache_insert((ULONG64)mod, NULL);
    }

    if (BaseOfImage) {
        *BaseOfImage = (PVOID)mod;
    }

    return (PVOID)mod;
}

static PRUNTIME_FUNCTION lookup_static_function_entry(DWORD64 ControlPc, PDWORD64 ImageBase)
{
    MOD_CACHE_ENTRY e;

    if (!mod_cache_find(ControlPc, &e)) {
        HMODULE mod = NULL;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)ControlPc, &mod) ||
            !mod) {
            return NULL;
        }

        if ((ULONG64)mod >= X64_MODH_BASE) {
            return NULL;
        }

        mod_cache_insert((ULONG64)mod, &e);
    }

    if (!e.pdata || !e.nrf) {
        return NULL;
    }

    const BYTE *img = (const BYTE *)e.base;
    DWORD rel = (DWORD)(ControlPc - e.base);
    PRUNTIME_FUNCTION tbl = e.pdata;
    DWORD lo = 0, hi = e.nrf;
    while (lo < hi) {
        DWORD mid = lo + (hi - lo) / 2;
        if (rel < tbl[mid].BeginAddress) {
            hi = mid;
        } else if (rel >= tbl[mid].EndAddress) {
            lo = mid + 1;
        } else {
            PRUNTIME_FUNCTION rf = &tbl[mid];
            /* Follow chained runtime function indirection (bit 0 of UnwindData). */
            for (int depth = 0; depth < 32 && (rf->UnwindData & RUNTIME_FUNCTION_INDIRECT);
                 depth++) {
                rf =
                    (PRUNTIME_FUNCTION)(img + (rf->UnwindData & ~(DWORD)RUNTIME_FUNCTION_INDIRECT));
            }

            if (ImageBase) {
                *ImageBase = e.base;
            }

            return rf;
        }
    }
    return NULL;
}

PRUNTIME_FUNCTION NTAPI RtlLookupFunctionEntry(DWORD64 ControlPc, PDWORD64 ImageBase,
                                               PUNWIND_HISTORY_TABLE HistoryTable)
{
    (void)HistoryTable;

    PRUNTIME_FUNCTION rf = lookup_static_function_entry(ControlPc, ImageBase);
    if (rf) {
        return rf;
    }

    rf = lookup_dynamic_function_entry(ControlPc, ImageBase);
    if (rf) {
        return rf;
    }

    if (ImageBase) {
        *ImageBase = 0;
    }

    return NULL;
}

/* --------------------------------------------------- RtlVirtualUnwind */

static ULONG64 *ctx_gpr(PCONTEXT c, unsigned reg)
{
    return (&c->Rax) + reg; /* exact order: RAX..R15 */
}

static M128A *ctx_xmm(PCONTEXT c, unsigned reg) { return (&c->Xmm0) + reg; }

static int code_slots(const UNWIND_CODE *c)
{
    switch (c->UnwindOp) {
    case UWOP_ALLOC_LARGE: return c->OpInfo == 0 ? 2 : 3;
    case UWOP_SAVE_NONVOL: return 2;
    case UWOP_SAVE_NONVOL_FAR: return 3;
    case UWOP_EPILOG: return 1;
    case UWOP_SPARE_CODE: return 2;
    case UWOP_SAVE_XMM128: return 2;
    case UWOP_SAVE_XMM128_FAR: return 3;
    default: return 1;
    }
}

/* Execute unwind codes for one UNWIND_INFO. Sets *popped_mach = 1 if
   UWOP_PUSH_MACHFRAME already updated RIP and RSP. */
static void unwind_prolog(const UNWIND_INFO *ui, ULONG64 prolog_off, PCONTEXT ctx,
                          PKNONVOLATILE_CONTEXT_POINTERS cp, int *popped_mach)
{
    unsigned i = 0;
    while (i < ui->CountOfCodes) {
        const UNWIND_CODE *c = &ui->UnwindCode[i];

        int slots = code_slots(c);
        if (i + (unsigned)slots > ui->CountOfCodes) {
            break;
        }

        if (c->UnwindOp == UWOP_EPILOG || c->CodeOffset > prolog_off) {
            i += (unsigned)slots;
            continue;
        }

        switch (c->UnwindOp) {
        case UWOP_PUSH_NONVOL: {
            ULONG64 *sp = (ULONG64 *)ctx->Rsp;
            *ctx_gpr(ctx, c->OpInfo) = *sp;

            if (cp) {
                cp->IntegerContext[c->OpInfo] = sp;
            }

            ctx->Rsp += 8;
            break;
        }
        case UWOP_ALLOC_LARGE: {
            ULONG64 sz = (c->OpInfo == 0) ? (ULONG64)ui->UnwindCode[i + 1].FrameOffset * 8
                                          : (ULONG64) * (const DWORD *)&ui->UnwindCode[i + 1];
            ctx->Rsp += sz;
            break;
        }
        case UWOP_ALLOC_SMALL: ctx->Rsp += (ULONG64)c->OpInfo * 8 + 8; break;
        case UWOP_SET_FPREG:
            ctx->Rsp = *ctx_gpr(ctx, ui->FrameRegister) - (ULONG64)ui->FrameOffset * 16;
            break;
        case UWOP_SAVE_NONVOL: {
            ULONG64 *addr = (ULONG64 *)(ctx->Rsp + (ULONG64)ui->UnwindCode[i + 1].FrameOffset * 8);
            *ctx_gpr(ctx, c->OpInfo) = *addr;

            if (cp) {
                cp->IntegerContext[c->OpInfo] = addr;
            }

            break;
        }
        case UWOP_SAVE_NONVOL_FAR: {
            ULONG64 *addr =
                (ULONG64 *)(ctx->Rsp + (ULONG64) * (const DWORD *)&ui->UnwindCode[i + 1]);
            *ctx_gpr(ctx, c->OpInfo) = *addr;

            if (cp) {
                cp->IntegerContext[c->OpInfo] = addr;
            }

            break;
        }
        case UWOP_SAVE_XMM128: {
            M128A *addr = (M128A *)(ctx->Rsp + (ULONG64)ui->UnwindCode[i + 1].FrameOffset * 16);
            *ctx_xmm(ctx, c->OpInfo) = *addr;

            if (cp) {
                cp->FloatingContext[c->OpInfo] = addr;
            }

            break;
        }
        case UWOP_SAVE_XMM128_FAR: {
            M128A *addr = (M128A *)(ctx->Rsp + (ULONG64) * (const DWORD *)&ui->UnwindCode[i + 1]);
            *ctx_xmm(ctx, c->OpInfo) = *addr;

            if (cp) {
                cp->FloatingContext[c->OpInfo] = addr;
            }

            break;
        }
        case UWOP_PUSH_MACHFRAME: {
            ULONG64 base = ctx->Rsp + (c->OpInfo ? 8 : 0);
            ctx->Rip = *(const ULONG64 *)(base + 0);
            ctx->Rsp = *(const ULONG64 *)(base + 24);
            *popped_mach = 1;
            break;
        }
        default: break;
        }
        i += (unsigned)slots;
    }
}

PEXCEPTION_ROUTINE NTAPI RtlVirtualUnwind(DWORD HandlerType, DWORD64 ImageBase, DWORD64 ControlPc,
                                          PRUNTIME_FUNCTION FunctionEntry, PCONTEXT ContextRecord,
                                          PVOID *HandlerData, PDWORD64 EstablisherFrame,
                                          PKNONVOLATILE_CONTEXT_POINTERS ContextPointers)
{
    PRUNTIME_FUNCTION rf = FunctionEntry;
    for (int d = 0; d < 32 && (rf->UnwindData & RUNTIME_FUNCTION_INDIRECT); d++) {
        rf = (PRUNTIME_FUNCTION)(ImageBase + (rf->UnwindData & ~(DWORD)RUNTIME_FUNCTION_INDIRECT));
    }
    const UNWIND_INFO *ui =
        (const UNWIND_INFO *)(ImageBase + (rf->UnwindData & ~(DWORD)RUNTIME_FUNCTION_INDIRECT));
    ULONG64 prolog_off = ControlPc - (ImageBase + rf->BeginAddress);
    int in_prolog = prolog_off < ui->SizeOfProlog;

    /* EstablisherFrame: RSP before unwinding when FrameRegister == 0,
       otherwise FrameRegister - FrameOffset*16 (once past SET_FPREG). */
    ULONG64 est = ContextRecord->Rsp;

    if (ui->FrameRegister != 0) {
        int fp_set = !in_prolog;

        if (in_prolog) {
            for (unsigned i = 0; i < ui->CountOfCodes;) {
                const UNWIND_CODE *c = &ui->UnwindCode[i];
                if (c->UnwindOp == UWOP_SET_FPREG && c->CodeOffset <= prolog_off) {
                    fp_set = 1;
                    break;
                }

                i += (unsigned)code_slots(c);
            }
        }

        if (fp_set) {
            est = *ctx_gpr(ContextRecord, ui->FrameRegister) - (ULONG64)ui->FrameOffset * 16;
        }
    }

    if (EstablisherFrame) {
        *EstablisherFrame = est;
    }

    int popped_mach = 0;
    const UNWIND_INFO *cur = ui;
    ULONG64 cur_off = prolog_off;
    for (int depth = 0; depth < 32; depth++) {
        unwind_prolog(cur, cur_off, ContextRecord, ContextPointers, &popped_mach);

        if (!(cur->Flags & UNW_FLAG_CHAININFO)) {
            break;
        }

        unsigned aligned = (cur->CountOfCodes + 1u) & ~1u;
        const RUNTIME_FUNCTION *chain = (const RUNTIME_FUNCTION *)&cur->UnwindCode[aligned];
        for (int d = 0; d < 32 && (chain->UnwindData & RUNTIME_FUNCTION_INDIRECT); d++) {
            chain = (const RUNTIME_FUNCTION *)(ImageBase + (chain->UnwindData &
                                                            ~(DWORD)RUNTIME_FUNCTION_INDIRECT));
        }
        cur = (const UNWIND_INFO *)(ImageBase +
                                    (chain->UnwindData & ~(DWORD)RUNTIME_FUNCTION_INDIRECT));
        cur_off = 0xFF; /* chained prolog already completed */

        if (EstablisherFrame && ui->FrameRegister == 0) {
            *EstablisherFrame =
                cur->FrameRegister
                    ? (*ctx_gpr(ContextRecord, cur->FrameRegister) - (ULONG64)cur->FrameOffset * 16)
                    : ContextRecord->Rsp;
        }
    }

    if (!popped_mach) {
        ContextRecord->Rip = *(const ULONG64 *)ContextRecord->Rsp;
        ContextRecord->Rsp += 8;
    }

    if (HandlerData) {
        *HandlerData = NULL;
    }

    if (!in_prolog && (cur->Flags & HandlerType)) {
        unsigned aligned = (cur->CountOfCodes + 1u) & ~1u;
        const DWORD *hptr = (const DWORD *)&cur->UnwindCode[aligned];

        if (HandlerData) {
            *HandlerData = (PVOID)(hptr + 1);
        }

        return (PEXCEPTION_ROUTINE)(ImageBase + *hptr);
    }

    return NULL;
}

/* --------------------------------------------------- RtlRestoreContext */

VOID NTAPI RtlRestoreContext(PCONTEXT ContextRecord, PEXCEPTION_RECORD ExceptionRecord)
{
    if (ExceptionRecord) {
        if (ExceptionRecord->ExceptionCode == (DWORD)STATUS_LONGJUMP &&
            ExceptionRecord->NumberParameters >= 1) {
            const PETRA_JUMP_BUFFER *jb =
                (const PETRA_JUMP_BUFFER *)ExceptionRecord->ExceptionInformation[0];
            ContextRecord->Rbx = jb->Rbx;
            ContextRecord->Rsp = jb->Rsp;
            ContextRecord->Rbp = jb->Rbp;
            ContextRecord->Rsi = jb->Rsi;
            ContextRecord->Rdi = jb->Rdi;
            ContextRecord->R12 = jb->R12;
            ContextRecord->R13 = jb->R13;
            ContextRecord->R14 = jb->R14;
            ContextRecord->R15 = jb->R15;
            ContextRecord->Rip = jb->Rip;
            ContextRecord->MxCsr = jb->MxCsr;
            ContextRecord->Xmm6 = jb->Xmm6;
            ContextRecord->Xmm7 = jb->Xmm7;
            ContextRecord->Xmm8 = jb->Xmm8;
            ContextRecord->Xmm9 = jb->Xmm9;
            ContextRecord->Xmm10 = jb->Xmm10;
            ContextRecord->Xmm11 = jb->Xmm11;
            ContextRecord->Xmm12 = jb->Xmm12;
            ContextRecord->Xmm13 = jb->Xmm13;
            ContextRecord->Xmm14 = jb->Xmm14;
            ContextRecord->Xmm15 = jb->Xmm15;
        } else if (ExceptionRecord->ExceptionCode == (DWORD)STATUS_UNWIND_CONSOLIDATE &&
                   ExceptionRecord->NumberParameters >= 1) {
            PVOID cb = (PVOID)ExceptionRecord->ExceptionInformation[0];
            ntdll_consolidate(ContextRecord, ExceptionRecord, cb);
        }
    }

    ntdll_restore_regs(ContextRecord);
}

/* --------------------------------------------------- RtlUnwindEx */

VOID NTAPI RtlUnwindEx(PVOID TargetFrame, PVOID TargetIp, PEXCEPTION_RECORD ExceptionRecord,
                       PVOID ReturnValue, PCONTEXT ContextRecord,
                       PUNWIND_HISTORY_TABLE HistoryTable)
{
    EXCEPTION_RECORD local_rec;
    ULONG64 slo, shi;
    stack_limits(&slo, &shi);

    RtlCaptureContext(ContextRecord);

    if (!ExceptionRecord) {
        mzero(&local_rec, sizeof local_rec);
        local_rec.ExceptionCode = (DWORD)STATUS_UNWIND;
        local_rec.ExceptionAddress = (PVOID)ContextRecord->Rip;
        ExceptionRecord = &local_rec;
    }

    ExceptionRecord->ExceptionFlags |=
        EXCEPTION_UNWINDING_F | (TargetFrame ? 0 : EXCEPTION_EXIT_UNWIND_F);

    int bad_stack = 0;

    if (TargetFrame &&
        ((ULONG64)TargetFrame < slo || (ULONG64)TargetFrame > shi || ((ULONG64)TargetFrame & 7))) {
        bad_stack = 1;
    }

    for (int step = 0; !bad_stack && step < 65536; step++) {
        ULONG64 prev_rip = ContextRecord->Rip;
        ULONG64 prev_rsp = ContextRecord->Rsp;
        DWORD64 img_base = 0;

        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(prev_rip, &img_base, HistoryTable);
        if (!rf) {
            if (ContextRecord->Rsp < slo || ContextRecord->Rsp + 8 > shi) {
                bad_stack = 1;
                break;
            }

            ContextRecord->Rip = *(const ULONG64 *)ContextRecord->Rsp;
            ContextRecord->Rsp += 8;

            if (!ContextRecord->Rip) {
                break;
            }

            continue;
        }

        CONTEXT next_ctx;
        mcopy(&next_ctx, ContextRecord, sizeof next_ctx);
        PVOID hdata = NULL;
        DWORD64 est = 0;
        PEXCEPTION_ROUTINE handler = RtlVirtualUnwind(UNW_FLAG_UHANDLER, img_base, prev_rip, rf,
                                                      &next_ctx, &hdata, &est, NULL);

        if (est < slo || est > shi || (est & 7)) {
            bad_stack = 1;
            break;
        }

        if (TargetFrame && est > (ULONG64)TargetFrame) {
            break;
        }

        int reached = (TargetFrame && est == (ULONG64)TargetFrame);
        int collided = 0;

        if (reached) {
            ExceptionRecord->ExceptionFlags |= EXCEPTION_TARGET_UNW_F;
            ContextRecord->Rax = (ULONG64)ReturnValue;
        }

        if (handler) {
            DISPATCHER_CONTEXT dc;
            mzero(&dc, sizeof dc);
            dc.ControlPc = prev_rip;
            dc.ImageBase = img_base;
            dc.FunctionEntry = rf;
            dc.EstablisherFrame = est;
            dc.TargetIp = reached ? (ULONG64)TargetIp : 0;
            dc.ContextRecord = ContextRecord;
            dc.LanguageHandler = handler;
            dc.HandlerData = hdata;
            dc.HistoryTable = HistoryTable;
            dc.ScopeIndex = 0;

            for (;;) {
                EXCEPTION_DISPOSITION disp = ntdll_call_unwind_handler(ExceptionRecord, (PVOID)est,
                                                                       ContextRecord, &dc, handler);
                if (disp == ExceptionContinueSearch) {
                    break;
                }

                if (disp == ExceptionCollidedUnwind) {
                    /* Adopt the collided frame's dispatcher context and keep unwinding. */
                    collided = 1;
                    prev_rip = dc.ControlPc;
                    img_base = dc.ImageBase;
                    rf = dc.FunctionEntry;
                    est = dc.EstablisherFrame;
                    handler = dc.LanguageHandler;
                    hdata = dc.HandlerData;

                    if (dc.ContextRecord && dc.ContextRecord != ContextRecord) {
                        mcopy(ContextRecord, dc.ContextRecord, sizeof *ContextRecord);
                    }

                    dc.ContextRecord = ContextRecord;

                    if (TargetFrame && est > (ULONG64)TargetFrame) {
                        bad_stack = 1;
                        break;
                    }

                    mcopy(&next_ctx, ContextRecord, sizeof next_ctx);

                    if (rf) {
                        PVOID dummy_hd = NULL;
                        DWORD64 dummy_est = 0;
                        RtlVirtualUnwind(UNW_FLAG_UHANDLER, img_base, prev_rip, rf, &next_ctx,
                                         &dummy_hd, &dummy_est, NULL);
                    }

                    reached = (TargetFrame && est == (ULONG64)TargetFrame);
                    if (reached) {
                        ExceptionRecord->ExceptionFlags |= EXCEPTION_TARGET_UNW_F;
                        ContextRecord->Rax = (ULONG64)ReturnValue;
                        dc.TargetIp = (ULONG64)TargetIp;
                    } else {
                        ExceptionRecord->ExceptionFlags &= ~EXCEPTION_TARGET_UNW_F;
                        dc.TargetIp = 0;
                    }

                    ExceptionRecord->ExceptionFlags |= EXCEPTION_COLLIDED_F;

                    if (!handler) {
                        break;
                    }

                    continue;
                }

                break;
            }
            ExceptionRecord->ExceptionFlags &= ~EXCEPTION_COLLIDED_F;
        }

        if (bad_stack) {
            break;
        }

        if (reached) {
            /* Keep ContextRecord (the target frame's own registers and RSP!),
               point RIP at TargetIp and RAX at ReturnValue, and restore. */
            ContextRecord->Rip = (ULONG64)TargetIp;
            ContextRecord->Rax = (ULONG64)ReturnValue;
            RtlRestoreContext(ContextRecord, ExceptionRecord);
        }

        if (next_ctx.Rsp < slo || next_ctx.Rsp > shi ||
            (!collided &&
             (next_ctx.Rsp < prev_rsp || (next_ctx.Rsp == prev_rsp && next_ctx.Rip == prev_rip)))) {
            bad_stack = 1;
            break;
        }

        mcopy(ContextRecord, &next_ctx, sizeof next_ctx);

        if (!ContextRecord->Rip) {
            break;
        }
    }

    /* Reached top of stack or invalid frame without reaching TargetFrame. */
    if (TargetFrame != NULL) {
        EXCEPTION_RECORD fail_rec;
        mzero(&fail_rec, sizeof fail_rec);
        fail_rec.ExceptionCode =
            bad_stack ? (DWORD)STATUS_BAD_STACK : (DWORD)STATUS_INVALID_UNWIND_TARGET;
        fail_rec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
        fail_rec.ExceptionAddress = (PVOID)ContextRecord->Rip;
        RtlRaiseException(&fail_rec);
        TerminateProcess(GetCurrentProcess(), fail_rec.ExceptionCode);
    }

    if (TargetIp != NULL) {
        ContextRecord->Rip = (ULONG64)TargetIp;
        ContextRecord->Rax = (ULONG64)ReturnValue;
        RtlRestoreContext(ContextRecord, ExceptionRecord);
    }
}

VOID NTAPI RtlUnwind(PVOID TargetFrame, PVOID TargetIp, PEXCEPTION_RECORD ExceptionRecord,
                     PVOID ReturnValue)
{
    CONTEXT ctx;
    RtlUnwindEx(TargetFrame, TargetIp, ExceptionRecord, ReturnValue, &ctx, NULL);
}

/* --------------------------------------------------- __C_specific_handler & _local_unwind */

typedef struct _PETRA_SCOPE_RECORD {
    DWORD BeginAddress;
    DWORD EndAddress;
    DWORD HandlerAddress;
    DWORD JumpTarget;
} PETRA_SCOPE_RECORD;

typedef struct _PETRA_SCOPE_TABLE {
    DWORD Count;
    PETRA_SCOPE_RECORD ScopeRecord[1];
} PETRA_SCOPE_TABLE;

typedef LONG(__cdecl *PETRA_SEH_FILTER)(PEXCEPTION_POINTERS ExceptionPointers,
                                        PVOID EstablisherFrame);
typedef VOID(__cdecl *PETRA_SEH_FINALLY)(BOOLEAN AbnormalTermination, PVOID EstablisherFrame);

EXCEPTION_DISPOSITION __cdecl __C_specific_handler(PEXCEPTION_RECORD ExceptionRecord,
                                                   PVOID EstablisherFrame, PCONTEXT ContextRecord,
                                                   PDISPATCHER_CONTEXT DispatcherContext)
{
    if (!ExceptionRecord || !DispatcherContext || !DispatcherContext->HandlerData) {
        return ExceptionContinueSearch;
    }

    const PETRA_SCOPE_TABLE *table = (const PETRA_SCOPE_TABLE *)DispatcherContext->HandlerData;
    DWORD64 base = DispatcherContext->ImageBase;
    DWORD pc = (DWORD)(DispatcherContext->ControlPc - base);
    DWORD flags = ExceptionRecord->ExceptionFlags;

    if (!(flags & EXCEPTION_UNWIND)) {
        /* Dispatch pass: run __except filters matching pc */
        EXCEPTION_POINTERS ep;
        ep.ExceptionRecord = ExceptionRecord;
        ep.ContextRecord = ContextRecord;

        for (DWORD i = DispatcherContext->ScopeIndex; i < table->Count; i++) {
            const PETRA_SCOPE_RECORD *r = &table->ScopeRecord[i];
            if (pc >= r->BeginAddress && pc < r->EndAddress && r->JumpTarget != 0) {
                LONG res;

                if (r->HandlerAddress == EXCEPTION_EXECUTE_HANDLER) {
                    res = EXCEPTION_EXECUTE_HANDLER;
                } else {
                    PETRA_SEH_FILTER flt = (PETRA_SEH_FILTER)(base + r->HandlerAddress);
                    res = flt(&ep, EstablisherFrame);
                }

                if (res < 0) {
                    if (ExceptionRecord->ExceptionFlags & EXCEPTION_NONCONTINUABLE) {
                        EXCEPTION_RECORD nc;
                        mzero(&nc, sizeof nc);
                        nc.ExceptionCode = STATUS_NONCONTINUABLE_EXCEPTION;
                        nc.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
                        nc.ExceptionRecord = ExceptionRecord;
                        nc.ExceptionAddress = (PVOID)DispatcherContext->ControlPc;
                        RtlRaiseException(&nc);
                        return ExceptionContinueSearch;
                    }

                    return ExceptionContinueExecution;
                }

                if (res > 0) {
                    RtlUnwindEx(EstablisherFrame, (PVOID)(base + r->JumpTarget), ExceptionRecord,
                                (PVOID)(ULONG_PTR)ExceptionRecord->ExceptionCode,
                                DispatcherContext->ContextRecord, DispatcherContext->HistoryTable);
                }
            }
        }
    } else {
        /* Unwind pass: run __finally handlers for scopes being exited */
        DWORD target_pc =
            (flags & EXCEPTION_TARGET_UNW_F) ? (DWORD)(DispatcherContext->TargetIp - base) : 0;

        for (DWORD i = DispatcherContext->ScopeIndex; i < table->Count; i++) {
            const PETRA_SCOPE_RECORD *r = &table->ScopeRecord[i];
            if (pc >= r->BeginAddress && pc < r->EndAddress) {
                if (flags & EXCEPTION_TARGET_UNW_F) {
                    /* Stop if target lies inside a scope sharing the same handler+target,
                       or target IS this scope's JumpTarget (an enclosing __except). */
                    int stop = 0;
                    for (DWORD j = 0; j < table->Count; j++) {
                        const PETRA_SCOPE_RECORD *s = &table->ScopeRecord[j];
                        if (target_pc >= s->BeginAddress && target_pc < s->EndAddress &&
                            s->HandlerAddress == r->HandlerAddress &&
                            s->JumpTarget == r->JumpTarget &&
                            (s == r || s->EndAddress <= r->BeginAddress ||
                             s->BeginAddress >= r->EndAddress)) {
                            stop = 1;
                            break;
                        }
                    }

                    if (stop) {
                        break;
                    }

                    if (r->JumpTarget != 0 && target_pc == r->JumpTarget) {
                        break;
                    }
                }

                if (r->JumpTarget == 0 && r->HandlerAddress != 0) {
                    DispatcherContext->ScopeIndex = i + 1;
                    PETRA_SEH_FINALLY fin = (PETRA_SEH_FINALLY)(base + r->HandlerAddress);
                    fin(TRUE, EstablisherFrame);
                }
            }
        }
    }

    return ExceptionContinueSearch;
}

VOID __cdecl _local_unwind(PVOID TargetFrame, PVOID TargetIp)
{
    CONTEXT ctx;
    RtlUnwindEx(TargetFrame, TargetIp, NULL, NULL, &ctx, NULL);
}

/* --------------------------------------------------- Vectored Exception Handlers */
#define MAX_VEH 16
typedef struct _VEH_ENTRY {
    ULONG64 id;
    PVECTORED_EXCEPTION_HANDLER fn;
} VEH_ENTRY;

static VEH_ENTRY g_veh[MAX_VEH];
static SRWLOCK g_veh_lock = SRWLOCK_INIT;
static int g_nveh;
static volatile LONG64 g_veh_next_id;

PVOID NTAPI RtlAddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{
    if (!Handler) {
        return NULL;
    }

    ULONG64 id = (ULONG64)_InterlockedIncrement64(&g_veh_next_id);
    if (!id) {
        id = (ULONG64)_InterlockedIncrement64(&g_veh_next_id);
    }

    AcquireSRWLockExclusive(&g_veh_lock);

    if (g_nveh >= MAX_VEH) {
        ReleaseSRWLockExclusive(&g_veh_lock);
        return NULL;
    }

    if (First) {
        for (int i = g_nveh; i > 0; i--) {
            g_veh[i] = g_veh[i - 1];
        }
        g_veh[0].id = id;
        g_veh[0].fn = Handler;
    } else {
        g_veh[g_nveh].id = id;
        g_veh[g_nveh].fn = Handler;
    }

    g_nveh++;
    ReleaseSRWLockExclusive(&g_veh_lock);
    return (PVOID)(ULONG_PTR)id;
}

ULONG NTAPI RtlRemoveVectoredExceptionHandler(PVOID Handle)
{
    ULONG64 id = (ULONG64)(ULONG_PTR)Handle;
    if (!id) {
        return 0;
    }

    ULONG removed = 0;
    AcquireSRWLockExclusive(&g_veh_lock);
    for (int i = 0; i < g_nveh; i++) {
        if (g_veh[i].id == id) {
            for (int j = i; j + 1 < g_nveh; j++) {
                g_veh[j] = g_veh[j + 1];
            }
            g_nveh--;
            g_veh[g_nveh].id = 0;
            g_veh[g_nveh].fn = NULL;
            removed = 1;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_veh_lock);
    return removed;
}

PVOID WINAPI AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{
    return RtlAddVectoredExceptionHandler(First, Handler);
}

ULONG WINAPI RemoveVectoredExceptionHandler(PVOID Handle)
{
    return RtlRemoveVectoredExceptionHandler(Handle);
}

/* Vectored continue handlers (VCH): kept separate from VEH so they do not
   intercept normal first-chance SEH/C++ exceptions. */
static VEH_ENTRY g_vch[MAX_VEH];
static int g_nvch;
static SRWLOCK g_vch_lock = SRWLOCK_INIT;

PVOID NTAPI RtlAddVectoredContinueHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{
    if (!Handler) {
        return NULL;
    }

    ULONG64 id = (ULONG64)_InterlockedIncrement64(&g_veh_next_id);
    if (!id) {
        id = (ULONG64)_InterlockedIncrement64(&g_veh_next_id);
    }

    AcquireSRWLockExclusive(&g_vch_lock);

    if (g_nvch >= MAX_VEH) {
        ReleaseSRWLockExclusive(&g_vch_lock);
        return NULL;
    }

    if (First) {
        for (int i = g_nvch; i > 0; i--) {
            g_vch[i] = g_vch[i - 1];
        }
        g_vch[0].id = id;
        g_vch[0].fn = Handler;
    } else {
        g_vch[g_nvch].id = id;
        g_vch[g_nvch].fn = Handler;
    }

    g_nvch++;
    ReleaseSRWLockExclusive(&g_vch_lock);
    return (PVOID)(ULONG_PTR)id;
}

ULONG NTAPI RtlRemoveVectoredContinueHandler(PVOID Handle)
{
    if (!Handle) {
        return 0;
    }

    ULONG64 id = (ULONG64)(ULONG_PTR)Handle;
    ULONG found = 0;
    AcquireSRWLockExclusive(&g_vch_lock);
    for (int i = 0; i < g_nvch; i++) {
        if (g_vch[i].id == id) {
            for (int j = i + 1; j < g_nvch; j++) {
                g_vch[j - 1] = g_vch[j];
            }
            g_nvch--;
            g_vch[g_nvch].id = 0;
            g_vch[g_nvch].fn = NULL;
            found = 1;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_vch_lock);
    return found;
}

PVOID WINAPI AddVectoredContinueHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{
    return RtlAddVectoredContinueHandler(First, Handler);
}

ULONG WINAPI RemoveVectoredContinueHandler(PVOID Handle)
{
    return RtlRemoveVectoredContinueHandler(Handle);
}

LONG NTAPI RtlInitializeCriticalSection(PRTL_CRITICAL_SECTION CriticalSection);
LONG NTAPI RtlEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection);
BOOLEAN NTAPI RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection);
LONG NTAPI RtlLeaveCriticalSection(PRTL_CRITICAL_SECTION CriticalSection);

static INIT_ONCE g_ldr_lock_once = INIT_ONCE_STATIC_INIT;
static RTL_CRITICAL_SECTION g_ldr_lock;

static BOOL CALLBACK ldr_lock_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    RtlInitializeCriticalSection(&g_ldr_lock);
    return TRUE;
}

static void ensure_ldr_lock(void)
{
    InitOnceExecuteOnce(&g_ldr_lock_once, ldr_lock_init_cb, NULL, NULL);
}

LONG NTAPI LdrLockLoaderLock(ULONG Flags, PULONG Disposition, PVOID *Cookie)
{
    if (Disposition) {
        *Disposition = LDR_LOCK_LOADER_LOCK_DISPOSITION_INVALID;
    }

    if (Cookie) {
        *Cookie = NULL;
    }

    if (!Cookie) {
        return STATUS_INVALID_PARAMETER;
    }

    if ((Flags & LDR_LOCK_LOADER_LOCK_FLAG_TRY_ONLY) && !Disposition) {
        return STATUS_INVALID_PARAMETER;
    }

    ensure_ldr_lock();

    if (Flags & LDR_LOCK_LOADER_LOCK_FLAG_TRY_ONLY) {
        if (!RtlTryEnterCriticalSection(&g_ldr_lock)) {
            *Disposition = LDR_LOCK_LOADER_LOCK_DISPOSITION_LOCK_NOT_ACQUIRED;
            return 0;
        }
    } else {
        RtlEnterCriticalSection(&g_ldr_lock);
    }

    if (Disposition) {
        *Disposition = LDR_LOCK_LOADER_LOCK_DISPOSITION_LOCK_ACQUIRED;
    }

    *Cookie = (PVOID)(ULONG_PTR)0x4C44524Cu;
    return STATUS_SUCCESS;
}

LONG NTAPI LdrUnlockLoaderLock(ULONG Flags, PVOID Cookie)
{
    (void)Flags;

    if (!Cookie) {
        return 0;
    }

    if (Cookie != (PVOID)(ULONG_PTR)0x4C44524Cu) {
        return STATUS_INVALID_PARAMETER;
    }

    ensure_ldr_lock();
    RtlLeaveCriticalSection(&g_ldr_lock);
    return STATUS_SUCCESS;
}

static void dispatch_vch(PEXCEPTION_POINTERS ep)
{
    VEH_ENTRY snap[MAX_VEH];
    AcquireSRWLockShared(&g_vch_lock);
    int nvch = g_nvch;
    for (int i = 0; i < nvch; i++) {
        snap[i] = g_vch[i];
    }
    ReleaseSRWLockShared(&g_vch_lock);
    for (int i = 0; i < nvch; i++) {
        int still = 0;
        AcquireSRWLockShared(&g_vch_lock);
        for (int j = 0; j < g_nvch; j++) {
            if (g_vch[j].id == snap[i].id) {
                still = 1;
                break;
            }
        }
        ReleaseSRWLockShared(&g_vch_lock);

        if (still && snap[i].fn) {
            LONG r = snap[i].fn(ep);
            if (r == EXCEPTION_CONTINUE_EXECUTION) {
                break;
            }
        }
    }
}

/* --------------------------------------------------- RtlDispatchException */

BOOLEAN NTAPI RtlDispatchException(PEXCEPTION_RECORD ExceptionRecord, PCONTEXT ContextRecord)
{
    EXCEPTION_POINTERS ep = {ExceptionRecord, ContextRecord};
    VEH_ENTRY snap[MAX_VEH];
    AcquireSRWLockShared(&g_veh_lock);
    int nveh = g_nveh;
    for (int i = 0; i < nveh; i++) {
        snap[i] = g_veh[i];
    }
    ReleaseSRWLockShared(&g_veh_lock);
    for (int i = 0; i < nveh; i++) {
        int still = 0;
        AcquireSRWLockShared(&g_veh_lock);
        for (int j = 0; j < g_nveh; j++) {
            if (g_veh[j].id == snap[i].id) {
                still = 1;
                break;
            }
        }
        ReleaseSRWLockShared(&g_veh_lock);

        if (still && snap[i].fn) {
            LONG r = snap[i].fn(&ep);
            if (r == EXCEPTION_CONTINUE_EXECUTION) {
                dispatch_vch(&ep);
                return TRUE;
            }
        }
    }

    CONTEXT ctx;
    ULONG64 slo, shi;
    stack_limits(&slo, &shi);
    mcopy(&ctx, ContextRecord, sizeof ctx);

    for (int step = 0; step < 65536; step++) {
        ULONG64 prev_rip = ctx.Rip;
        ULONG64 prev_rsp = ctx.Rsp;
        DWORD64 img_base = 0;

        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(prev_rip, &img_base, NULL);
        if (!rf) {
            if (ctx.Rsp < slo || ctx.Rsp + 8 > shi) {
                break;
            }

            ctx.Rip = *(const ULONG64 *)ctx.Rsp;
            ctx.Rsp += 8;

            if (!ctx.Rip) {
                break;
            }

            continue;
        }

        PVOID hdata = NULL;
        DWORD64 est = 0;
        PEXCEPTION_ROUTINE handler =
            RtlVirtualUnwind(UNW_FLAG_EHANDLER, img_base, prev_rip, rf, &ctx, &hdata, &est, NULL);

        if (est < slo || est > shi || (est & 7)) {
            break;
        }

        if (handler) {
            DISPATCHER_CONTEXT dc;
            mzero(&dc, sizeof dc);
            dc.ControlPc = prev_rip;
            dc.ImageBase = img_base;
            dc.FunctionEntry = rf;
            dc.EstablisherFrame = est;
            dc.TargetIp = 0;
            dc.ContextRecord = &ctx;
            dc.LanguageHandler = handler;
            dc.HandlerData = hdata;
            dc.HistoryTable = NULL;
            dc.ScopeIndex = 0;

            EXCEPTION_DISPOSITION disp = handler(ExceptionRecord, (PVOID)est, ContextRecord, &dc);
            if (disp == ExceptionContinueExecution) {
                dispatch_vch(&ep);
                return TRUE;
            }
        }

        if (!ctx.Rip || ctx.Rsp < slo || ctx.Rsp > shi || ctx.Rsp < prev_rsp ||
            (ctx.Rsp == prev_rsp && ctx.Rip == prev_rip)) {
            break;
        }
    }
    return FALSE;
}

/* --------------------------------------------------- Raise & Dispatcher */

static void fmt_hex(char *dst, ULONG64 v)
{
    static const char hx[] = "0123456789ABCDEF";
    for (int i = 15; i >= 0; i--) {
        dst[i] = hx[v & 15];
        v >>= 4;
    }
}

/* Print the call stack of ctx: up to 16 return addresses as "module+0xOFFSET",
   found with RtlLookupFunctionEntry + RtlVirtualUnwind. A frame without
   .pdata is a leaf (return address at RSP); RSP must stay inside the stack. */
static void print_call_stack(const CONTEXT *start)
{
    CONTEXT c = *start;
    ULONG64 lo, hi;
    stack_limits(&lo, &hi);
    OutputDebugStringA("  call stack:\n");
    for (int i = 0; i < 16; i++) {
        DWORD64 base = 0;
        ULONG64 sp = c.Rsp;

        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip - (i ? 1 : 0), &base, NULL);
        if (rf) {
            PVOID hdata = NULL;
            DWORD64 est = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, rf, &c, &hdata, &est, NULL);
        } else {
            if (c.Rsp < lo || c.Rsp + 8 > hi) {
                break;
            }

            c.Rip = *(const ULONG64 *)c.Rsp;
            c.Rsp += 8;
        }

        if (!c.Rip || c.Rsp <= sp || c.Rsp > hi) {
            break;
        }

        char line[MAX_PATH + 40], name[MAX_PATH];
        PVOID mod = NULL;
        RtlPcToFileHeader((PVOID)c.Rip, &mod);
        DWORD n = mod ? GetModuleFileNameA((HMODULE)mod, name, MAX_PATH) : 0;
        DWORD b = n;
        while (b && name[b - 1] != '\\' && name[b - 1] != '/' && name[b - 1] != ':') {
            b--;
        }
        char *q = line;
        mcopy(q, "    ", 4);
        q += 4;

        if (n && n < MAX_PATH) {
            mcopy(q, name + b, n - b);
            q += n - b;
            mcopy(q, "+0x", 3);
            q += 3;
        } else {
            mcopy(q, "0x", 2);
            q += 2;
        }

        fmt_hex(q, mod ? c.Rip - (ULONG64)mod : c.Rip);
        q += 16;
        *q++ = '\n';
        *q = 0;
        OutputDebugStringA(line);

        if (!mod) {
            break;
        }
    }
}

static void unhandled_exit(PEXCEPTION_RECORD rec, PCONTEXT ctx)
{
    char msg[160];
    static const char p1[] = "*** unhandled exc 0x", p2[] = " at RIP 0x", p3[] = " (off +0x",
                      p4[] = ") info0=0x", p5[] = " info1=0x";
    char *q = msg;
    mcopy(q, p1, sizeof(p1) - 1);
    q += sizeof(p1) - 1;
    fmt_hex(q, rec->ExceptionCode);
    q += 16;
    mcopy(q, p2, sizeof(p2) - 1);
    q += sizeof(p2) - 1;
    fmt_hex(q, ctx->Rip);
    q += 16;
    PVOID base = NULL;
    RtlPcToFileHeader((PVOID)ctx->Rip, &base);
    mcopy(q, p3, sizeof(p3) - 1);
    q += sizeof(p3) - 1;
    fmt_hex(q, base ? (ctx->Rip - (ULONG64)base) : 0);
    q += 16;
    mcopy(q, p4, sizeof(p4) - 1);
    q += sizeof(p4) - 1;
    fmt_hex(q, rec->NumberParameters > 0 ? rec->ExceptionInformation[0] : 0);
    q += 16;
    mcopy(q, p5, sizeof(p5) - 1);
    q += sizeof(p5) - 1;
    fmt_hex(q, rec->NumberParameters > 1 ? rec->ExceptionInformation[1] : 0);
    q += 16;
    *q++ = '\n';
    *q = 0;
    OutputDebugStringA(msg);

    if (rec->ExceptionCode == 0xE06D7363u && rec->NumberParameters >= 2 &&
        rec->ExceptionInformation[0] == 0x19930520ull) {
        ULONG64 obj = rec->ExceptionInformation[1];
        if (obj >= 0x10000ull && obj < USER_MAX && (obj & 7) == 0) {
            ULONG64 whatp = *(const ULONG64 *)(obj + 8);
            if (whatp >= 0x10000ull && whatp < USER_MAX) {
                const char *s = (const char *)whatp;
                char wbuf[160];
                mcopy(wbuf, "  C++ what(): ", 14);
                int k = 0;
                while (k < 140 && s[k] >= 0x20 && s[k] < 0x7F) {
                    wbuf[14 + k] = s[k];
                    k++;
                }

                if (k > 0) {
                    wbuf[14 + k] = '\n';
                    wbuf[15 + k] = 0;
                    OutputDebugStringA(wbuf);
                }
            }
        }
    }

    {
        char r2[160];
        char *p = r2;
        mcopy(p, "  RAX=", 6);
        p += 6;
        fmt_hex(p, ctx->Rax);
        p += 16;
        mcopy(p, " RBX=", 5);
        p += 5;
        fmt_hex(p, ctx->Rbx);
        p += 16;
        mcopy(p, " RBP=", 5);
        p += 5;
        fmt_hex(p, ctx->Rbp);
        p += 16;
        mcopy(p, " RSP=", 5);
        p += 5;
        fmt_hex(p, ctx->Rsp);
        p += 16;
        *p++ = '\n';
        *p = 0;
        OutputDebugStringA(r2);
    }
    print_call_stack(ctx);

    EXCEPTION_POINTERS ep = {rec, ctx};
    UnhandledExceptionFilter(&ep);
    TerminateProcess(GetCurrentProcess(), rec->ExceptionCode);
}

VOID NTAPI RtlRaiseException(PEXCEPTION_RECORD ExceptionRecord)
{
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    /* Context captured inside RtlRaiseException: unwind one frame to the caller
       so ExceptionAddress and ContextRecord reflect the RaiseException caller. */
    DWORD64 img_base = 0;

    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &img_base, NULL);
    if (rf) {
        PVOID hdata = NULL;
        DWORD64 est = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, img_base, ctx.Rip, rf, &ctx, &hdata, &est, NULL);
    }

    if (!ExceptionRecord->ExceptionAddress) {
        ExceptionRecord->ExceptionAddress = (PVOID)ctx.Rip;
    }

    if (RtlDispatchException(ExceptionRecord, &ctx)) {
        RtlRestoreContext(&ctx, NULL);
    }

    unhandled_exit(ExceptionRecord, &ctx);
}

VOID WINAPI RaiseException(DWORD dwExceptionCode, DWORD dwExceptionFlags, DWORD nNumberOfArguments,
                           const ULONG_PTR *lpArguments)
{
    EXCEPTION_RECORD rec;
    mzero(&rec, sizeof rec);
    rec.ExceptionCode = dwExceptionCode;
    rec.ExceptionFlags = dwExceptionFlags & EXCEPTION_NONCONTINUABLE;

    if (lpArguments && nNumberOfArguments) {
        if (nNumberOfArguments > EXCEPTION_MAXIMUM_PARAMETERS) {
            nNumberOfArguments = EXCEPTION_MAXIMUM_PARAMETERS;
        }

        rec.NumberParameters = nNumberOfArguments;
        for (DWORD i = 0; i < nNumberOfArguments; i++) {
            rec.ExceptionInformation[i] = lpArguments[i];
        }
    }

    RtlRaiseException(&rec);
}

VOID ki_user_exception_dispatch_c(PEXCEPTION_RECORD ExceptionRecord, PCONTEXT ContextRecord)
{
    if (RtlDispatchException(ExceptionRecord, ContextRecord)) {
        RtlRestoreContext(ContextRecord, NULL);
    }

    unhandled_exit(ExceptionRecord, ContextRecord);
}

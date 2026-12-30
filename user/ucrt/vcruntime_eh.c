/* vcruntime_eh.c -- Windows x64 SEH + MSVC C++ EH (FH3 & FH4)
 * for PetraOS vcruntime140.dll.
 *
 * Supports:
 *   - __C_specific_handler, __C_specific_handler_noexcept, _local_unwind
 *   - _CxxThrowException (including rethrow), __DestructExceptionObject
 *   - __CxxFrameHandler3 (FH3: /d2FH4- & older MSVC binaries)
 *   - __CxxFrameHandler4 (FH4: default MSVC 2019/2022/2026 compressed tables)
 *   - __CxxDetectRethrow, __CxxExceptionFilter, __CxxQueryExceptionSize,
 *     __CxxRegisterExceptionObject, __CxxUnregisterExceptionObject
 */
#include "vcruntime_int.h"

/* --------------------------------------------------- Common helpers */

void *vcr_adjust_pointer(void *obj, const VCR_PMD *pmd)
{
    if (!obj || !pmd) {
        return obj;
    }

    char *p = (char *)obj + pmd->mdisp;

    if (pmd->pdisp >= 0) {
        const char *vbptr = *(const char *const *)((char *)obj + pmd->pdisp);
        int32_t vboff = *(const int32_t *)(vbptr + pmd->vdisp);
        p += (ptrdiff_t)pmd->pdisp + (ptrdiff_t)vboff;
    }

    return p;
}

static int vcr_is_cxx_exception(const EXCEPTION_RECORD *rec)
{
    return rec && rec->ExceptionCode == VCR_CXX_EXCEPTION_CODE && rec->NumberParameters >= 3 &&
           (rec->ExceptionInformation[0] == VCR_EH_MAGIC_NUMBER1 ||
            rec->ExceptionInformation[0] == VCR_EH_MAGIC_NUMBER2 ||
            rec->ExceptionInformation[0] == VCR_EH_MAGIC_NUMBER3 ||
            rec->ExceptionInformation[0] == VCR_EH_PURE_MAGIC);
}

static void vcr_destroy_cxx_obj(const EXCEPTION_RECORD *rec)
{
    if (!vcr_is_cxx_exception(rec) || rec->NumberParameters < 4) {
        return;
    }

    void *obj = (void *)rec->ExceptionInformation[1];
    const VCR_THROW_INFO *ti = (const VCR_THROW_INFO *)rec->ExceptionInformation[2];

    const char *tbase = (const char *)rec->ExceptionInformation[3];
    if (!obj || !ti || !tbase || !ti->pmfnUnwind) {
        return;
    }

    void *dtor = (void *)(tbase + ti->pmfnUnwind);
    vcr_call_dtor(dtor, obj);
}

void __cdecl __DestructExceptionObject(PEXCEPTION_RECORD pExcept, unsigned char fThrowNotAllowed)
{
    (void)fThrowNotAllowed;

    if (!vcr_is_cxx_exception(pExcept)) {
        return;
    }

    vcr_destroy_cxx_obj(pExcept);
}

void __cdecl _CxxThrowException(void *pExceptionObject, const VCR_THROW_INFO *pThrowInfo)
{
    VCR_PTD *ptd = vcr_get_ptd();
    ULONG_PTR params[4];

    if (!pExceptionObject && !pThrowInfo) {
        /* Rethrow: `throw;` */
        if (!ptd->cur_exc) {
            __std_terminate();
            return;
        }

        if (!vcr_is_cxx_exception(ptd->cur_exc)) {
            typedef VOID(NTAPI * pfn_rtl_raise_exc)(PEXCEPTION_RECORD);
            EXCEPTION_RECORD rec_copy = *ptd->cur_exc;
            rec_copy.ExceptionRecord = NULL;
            rec_copy.ExceptionFlags &= ~VCR_EXCEPTION_UNWIND;
            HMODULE hnt = GetModuleHandleA("ntdll.dll");

            pfn_rtl_raise_exc pRtlRaise =
                hnt ? (pfn_rtl_raise_exc)GetProcAddress(hnt, "RtlRaiseException") : NULL;
            if (pRtlRaise) {
                pRtlRaise(&rec_copy);
            } else {
                RaiseException(rec_copy.ExceptionCode, rec_copy.ExceptionFlags,
                               rec_copy.NumberParameters, rec_copy.ExceptionInformation);
            }

            __std_terminate();
            return;
        }

        void *rethrow_obj = (void *)ptd->cur_exc->ExceptionInformation[1];
        for (VCR_CATCH_FRAME *cf = ptd->catch_top; cf; cf = cf->prev) {
            if (cf->exc_obj == rethrow_obj) {
                cf->rethrown = 1;
            }
        }
        params[0] = ptd->cur_exc->ExceptionInformation[0];
        params[1] = ptd->cur_exc->ExceptionInformation[1];
        params[2] = ptd->cur_exc->ExceptionInformation[2];
        params[3] = ptd->cur_exc->NumberParameters >= 4 ? ptd->cur_exc->ExceptionInformation[3] : 0;
    } else {
        PVOID img_base = NULL;

        if (pThrowInfo) {
            RtlPcToFileHeader((PVOID)pThrowInfo, &img_base);
        }

        params[0] = VCR_EH_MAGIC_NUMBER1;
        params[1] = (ULONG_PTR)pExceptionObject;
        params[2] = (ULONG_PTR)pThrowInfo;
        params[3] = (ULONG_PTR)img_base;
    }

    ptd->uncaught_count++;
    RaiseException(VCR_CXX_EXCEPTION_CODE, EXCEPTION_NONCONTINUABLE, 4, params);
    __std_terminate();
}

/* --------------------------------------------------- Type matching & catch object copy */

static int vcr_match_type(const VCR_TYPE_DESCRIPTOR *catch_td, uint32_t catch_adj,
                          const VCR_THROW_INFO *ti, const char *tbase,
                          const VCR_CATCHABLE_TYPE **out_ct)
{
    if (!catch_td || catch_td->name[0] == '\0') {
        /* catch(...) */
        if (out_ct) {
            *out_ct = NULL;
        }

        return 1;
    }

    if (!ti || !tbase || !ti->pCatchableTypeArray) {
        return 0;
    }

    /* Check top-level cv-qualifiers on throw vs catch */
    if ((ti->attributes & TI_IsConst) && !(catch_adj & HT_IsConst)) {
        return 0;
    }

    if ((ti->attributes & TI_IsVolatile) && !(catch_adj & HT_IsVolatile)) {
        return 0;
    }

    if ((ti->attributes & TI_IsUnaligned) && !(catch_adj & HT_IsUnaligned)) {
        return 0;
    }

    const VCR_CATCHABLE_TYPE_ARRAY *cta =
        (const VCR_CATCHABLE_TYPE_ARRAY *)(tbase + ti->pCatchableTypeArray);
    for (int32_t i = 0; i < cta->nCatchableTypes; i++) {
        const VCR_CATCHABLE_TYPE *ct =
            (const VCR_CATCHABLE_TYPE *)(tbase + cta->arrayOfCatchableTypes[i]);
        const VCR_TYPE_DESCRIPTOR *throw_td = (const VCR_TYPE_DESCRIPTOR *)(tbase + ct->pType);

        if (throw_td == catch_td || vcr_strcmp(throw_td->name, catch_td->name) == 0) {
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

static void vcr_build_catch_object(void *catch_slot, uint32_t catch_adj, void *thrown_obj,
                                   const VCR_CATCHABLE_TYPE *ct, const char *tbase)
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
                    vcr_adjust_pointer(*(void **)thrown_obj, &ct->thisDisplacement);
            }

            *(void **)catch_slot = thrown_obj;
        } else {
            void *adj = vcr_adjust_pointer(thrown_obj, &ct->thisDisplacement);
            *(void **)catch_slot = adj;
        }

        return;
    }

    if (ct->properties & CT_IsSimpleType) {
        if (ct->sizeOrOffset > 0) {
            memcpy(catch_slot, thrown_obj, (size_t)ct->sizeOrOffset);
        }

        if (ct->sizeOrOffset == (int32_t)sizeof(void *) && *(void **)catch_slot != NULL) {
            /* Pointer adjustment for pointer-to-class catch */
            *(void **)catch_slot = vcr_adjust_pointer(*(void **)catch_slot, &ct->thisDisplacement);
        }

        return;
    }

    void *adj = vcr_adjust_pointer(thrown_obj, &ct->thisDisplacement);

    if (ct->copyFunction == 0) {
        if (ct->sizeOrOffset > 0) {
            memcpy(catch_slot, adj, (size_t)ct->sizeOrOffset);
        }
    } else {
        void *ctor = (void *)(tbase + ct->copyFunction);

        if (ct->properties & CT_HasVirtualBase) {
            vcr_call_copy_ctor_vb(ctor, catch_slot, adj, 1);
        } else {
            vcr_call_copy_ctor(ctor, catch_slot, adj);
        }
    }
}

/* --------------------------------------------------- SEH: __C_specific_handler */

typedef struct _VCR_SCOPE_RECORD {
    DWORD BeginAddress;
    DWORD EndAddress;
    DWORD HandlerAddress;
    DWORD JumpTarget;
} VCR_SCOPE_RECORD;

typedef struct _VCR_SCOPE_TABLE {
    DWORD Count;
    VCR_SCOPE_RECORD ScopeRecord[1];
} VCR_SCOPE_TABLE;

typedef LONG(__cdecl *VCR_SEH_FILTER)(PEXCEPTION_POINTERS ExceptionPointers,
                                      PVOID EstablisherFrame);
typedef VOID(__cdecl *VCR_SEH_FINALLY)(BOOLEAN AbnormalTermination, PVOID EstablisherFrame);

EXCEPTION_DISPOSITION __cdecl __C_specific_handler(PEXCEPTION_RECORD ExceptionRecord,
                                                   PVOID EstablisherFrame, PCONTEXT ContextRecord,
                                                   PDISPATCHER_CONTEXT DispatcherContext)
{
    if (!ExceptionRecord || !DispatcherContext || !DispatcherContext->HandlerData) {
        return ExceptionContinueSearch;
    }

    const VCR_SCOPE_TABLE *table = (const VCR_SCOPE_TABLE *)DispatcherContext->HandlerData;
    DWORD64 base = DispatcherContext->ImageBase;
    DWORD pc = (DWORD)(DispatcherContext->ControlPc - base);
    DWORD flags = ExceptionRecord->ExceptionFlags;

    if (!(flags & VCR_EXCEPTION_UNWIND)) {
        EXCEPTION_POINTERS ep;
        ep.ExceptionRecord = ExceptionRecord;
        ep.ContextRecord = ContextRecord;

        for (DWORD i = DispatcherContext->ScopeIndex; i < table->Count; i++) {
            const VCR_SCOPE_RECORD *r = &table->ScopeRecord[i];
            if (pc >= r->BeginAddress && pc < r->EndAddress && r->JumpTarget != 0) {
                LONG res;

                if (r->HandlerAddress == EXCEPTION_EXECUTE_HANDLER) {
                    res = EXCEPTION_EXECUTE_HANDLER;
                } else {
                    VCR_SEH_FILTER flt = (VCR_SEH_FILTER)(base + r->HandlerAddress);
                    res = flt(&ep, EstablisherFrame);
                }

                if (res < 0) {
                    if (flags & EXCEPTION_NONCONTINUABLE) {
                        RaiseException((DWORD)STATUS_NONCONTINUABLE_EXCEPTION,
                                       EXCEPTION_NONCONTINUABLE, 0, NULL);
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
        DWORD target_pc =
            (flags & VCR_EXCEPTION_TARGET_UNWIND) ? (DWORD)(DispatcherContext->TargetIp - base) : 0;

        for (DWORD i = DispatcherContext->ScopeIndex; i < table->Count; i++) {
            const VCR_SCOPE_RECORD *r = &table->ScopeRecord[i];
            if (pc >= r->BeginAddress && pc < r->EndAddress) {
                if (flags & VCR_EXCEPTION_TARGET_UNWIND) {
                    int stop = 0;
                    for (DWORD j = 0; j < table->Count; j++) {
                        const VCR_SCOPE_RECORD *s = &table->ScopeRecord[j];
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
                        /* Swallowing a C++ exception via __except: inner frames have
                           unwound, so update uncaught_count and destroy the object now. */
                        if (vcr_is_cxx_exception(ExceptionRecord)) {
                            VCR_PTD *ptd = vcr_get_ptd();
                            if (ptd->uncaught_count > 0) {
                                ptd->uncaught_count--;
                            }

                            __DestructExceptionObject(ExceptionRecord, TRUE);
                        }

                        break;
                    }
                }

                if (r->JumpTarget == 0 && r->HandlerAddress != 0) {
                    DispatcherContext->ScopeIndex = i + 1;
                    VCR_SEH_FINALLY fin = (VCR_SEH_FINALLY)(base + r->HandlerAddress);
                    fin(TRUE, EstablisherFrame);
                }
            }
        }
    }

    return ExceptionContinueSearch;
}

EXCEPTION_DISPOSITION __cdecl __C_specific_handler_noexcept(PEXCEPTION_RECORD ExceptionRecord,
                                                            PVOID EstablisherFrame,
                                                            PCONTEXT ContextRecord,
                                                            PDISPATCHER_CONTEXT DispatcherContext)
{
    EXCEPTION_DISPOSITION disp =
        __C_specific_handler(ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext);
    if (!(ExceptionRecord->ExceptionFlags & VCR_EXCEPTION_UNWIND) &&
        disp == ExceptionContinueSearch && vcr_is_cxx_exception(ExceptionRecord)) {
        __std_terminate();
    }

    return disp;
}

void __cdecl _local_unwind(void *frame, void *target_ip)
{
    CONTEXT ctx;
    RtlUnwindEx(frame, target_ip, NULL, NULL, &ctx, NULL);
}

/* --------------------------------------------------- Catch guard consolidation callback */

/* Stored on the search-pass stack (still live during consolidation!). */
typedef struct _VCR_CATCH_DESC {
    PEXCEPTION_RECORD orig_exc;
    PCONTEXT orig_ctx;
    void *establisher_frame;
    void *parent_frame;
    void *handler_addr;
    void *catch_slot;
    uint32_t catch_adj;
    const VCR_CATCHABLE_TYPE *ct;
    int32_t try_low;
    int32_t catch_high;
    int is_fh4;
    int64_t *fh3_unwind_help;
    void *cont_addr[2];
    int cont_count;
} VCR_CATCH_DESC;

/* Called by ntdll_consolidate_tramp (or Windows ntdll!RtlRestoreContext) on the
   unconsolidated stack so the thrown C++ exception object stays alive while the
   catch funclet executes. Returns the continuation address in the parent function. */
static PVOID __cdecl vcr_catch_guard_callback(PEXCEPTION_RECORD rec)
{
    VCR_CATCH_DESC *desc = (VCR_CATCH_DESC *)rec->ExceptionInformation[1];
    VCR_PTD *ptd = vcr_get_ptd();

    PEXCEPTION_RECORD prev_exc = ptd->cur_exc;
    PCONTEXT prev_ctx = ptd->cur_ctx;
    int is_cxx = vcr_is_cxx_exception(desc->orig_exc);

    if (is_cxx && ptd->uncaught_count > 0) {
        ptd->uncaught_count--;
    }

    ptd->cur_exc = desc->orig_exc;
    ptd->cur_ctx = desc->orig_ctx;

    VCR_CATCH_FRAME frame;
    frame.prev = ptd->catch_top;
    frame.establisher_frame = desc->establisher_frame;
    frame.parent_frame = desc->parent_frame;
    frame.try_low = desc->try_low;
    frame.catch_high = desc->catch_high;
    frame.exc_obj = is_cxx ? (void *)desc->orig_exc->ExceptionInformation[1] : NULL;
    frame.rethrown = 0;
    ptd->catch_top = &frame;

    void *cont = NULL;

    __try {
        if (is_cxx && desc->catch_slot && desc->ct) {
            const char *tbase = (const char *)desc->orig_exc->ExceptionInformation[3];
            vcr_build_catch_object(desc->catch_slot, desc->catch_adj,
                                   (void *)desc->orig_exc->ExceptionInformation[1], desc->ct,
                                   tbase);
        }

        cont = vcr_call_funclet(desc->handler_addr, desc->parent_frame);
    } __finally {
        int abnormal = AbnormalTermination() ? 1 : 0;
        ptd->catch_top = frame.prev;
        ptd->cur_exc = prev_exc;
        ptd->cur_ctx = prev_ctx;

        /* Record that establisher_frame was already unwound to try_low so when the
           outer unwind immediately visits establisher_frame, FH4 does not re-destroy
           objects constructed inside the already-unwound try block. */
        if (abnormal && desc->is_fh4 && ptd->unwound_depth < VCR_MAX_UNWOUND) {
            ptd->unwound_frame[ptd->unwound_depth] = frame.establisher_frame;
            ptd->unwound_state[ptd->unwound_depth] = frame.try_low;
            ptd->unwound_depth++;
        }

        /* Destroy the caught exception object unless:
           - it was rethrown out of this catch (and we are unwinding abnormally), OR
           - an outer catch frame on catch_stack owns the exact same exc_obj!
           If the rethrow is not propagating out of this catch (swallowed or replaced),
           clear rethrown on outer frames owning the same exc_obj so they destroy it. */
        if (is_cxx && frame.exc_obj) {
            int keep_for_rethrow = (frame.rethrown && abnormal);
            int owned_by_outer = 0;
            for (VCR_CATCH_FRAME *cf = ptd->catch_top; cf; cf = cf->prev) {
                if (cf->exc_obj == frame.exc_obj) {
                    owned_by_outer = 1;

                    if (!keep_for_rethrow) {
                        cf->rethrown = 0;
                    }
                }
            }

            if (!keep_for_rethrow && !owned_by_outer) {
                vcr_destroy_cxx_obj(desc->orig_exc);
            }
        }
    }

    if (desc->fh3_unwind_help) {
        *desc->fh3_unwind_help = -2;
    }

    if (desc->is_fh4 && (ULONG_PTR)cont < 2u) {
        ULONG_PTR idx = (ULONG_PTR)cont;
        if ((int)idx < desc->cont_count) {
            cont = desc->cont_addr[idx];
        }
    }

    return cont;
}

static void vcr_transfer_to_catch(PVOID establisher_frame, PDISPATCHER_CONTEXT dc,
                                  VCR_CATCH_DESC *desc)
{
    EXCEPTION_RECORD crec;
    memset(&crec, 0, sizeof(crec));
    crec.ExceptionCode = (DWORD)STATUS_UNWIND_CONSOLIDATE;
    crec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    crec.NumberParameters = 4;
    crec.ExceptionInformation[0] = (ULONG_PTR)vcr_catch_guard_callback;
    crec.ExceptionInformation[1] = (ULONG_PTR)desc;
    crec.ExceptionInformation[2] = (ULONG_PTR)desc->parent_frame;
    crec.ExceptionInformation[3] = (ULONG_PTR)(int64_t)desc->try_low;

    RtlUnwindEx(establisher_frame, (PVOID)dc->ControlPc, &crec, NULL, dc->ContextRecord,
                dc->HistoryTable);
}

/* --------------------------------------------------- FH3 (__CxxFrameHandler3) */

typedef struct _FH3_FUNC_INFO {
    uint32_t magicNumber;
    int32_t maxState;
    int32_t dispUnwindMap;
    uint32_t nTryBlocks;
    int32_t dispTryBlockMap;
    uint32_t nIPMapEntries;
    int32_t dispIPtoStateMap;
    int32_t dispUnwindHelp;
    int32_t dispESTypeList;
    int32_t EHFlags;
} FH3_FUNC_INFO;

typedef struct _FH3_UNWIND_MAP_ENTRY {
    int32_t toState;
    int32_t action;
} FH3_UNWIND_MAP_ENTRY;

typedef struct _FH3_TRY_BLOCK {
    int32_t tryLow;
    int32_t tryHigh;
    int32_t catchHigh;
    int32_t nCatches;
    int32_t dispHandlerArray;
} FH3_TRY_BLOCK;

typedef struct _FH3_HANDLER_TYPE {
    uint32_t adjectives;
    int32_t dispType;
    int32_t dispCatchObj;
    int32_t dispOfHandler;
    int32_t dispFrame;
} FH3_HANDLER_TYPE;

typedef struct _FH3_IP_TO_STATE {
    uint32_t ip;
    int32_t state;
} FH3_IP_TO_STATE;

static int32_t fh3_ip_to_state(const FH3_FUNC_INFO *fi, DWORD64 base, DWORD64 pc)
{
    if (!fi->nIPMapEntries || !fi->dispIPtoStateMap) {
        return -1;
    }

    const FH3_IP_TO_STATE *map = (const FH3_IP_TO_STATE *)(base + fi->dispIPtoStateMap);
    uint32_t rel = (uint32_t)(pc - base);
    int32_t state = -1;
    for (uint32_t i = 0; i < fi->nIPMapEntries; i++) {
        if (rel < map[i].ip) {
            break;
        }

        state = map[i].state;
    }
    return state;
}

static const FH3_TRY_BLOCK *fh3_find_enclosing_try(const FH3_FUNC_INFO *fi, DWORD64 base,
                                                   int32_t state)
{
    if (!fi->nTryBlocks || !fi->dispTryBlockMap) {
        return NULL;
    }

    const FH3_TRY_BLOCK *tbs = (const FH3_TRY_BLOCK *)(base + fi->dispTryBlockMap);
    const FH3_TRY_BLOCK *best = NULL;
    for (uint32_t i = 0; i < fi->nTryBlocks; i++) {
        if (state > tbs[i].tryHigh && state <= tbs[i].catchHigh) {
            if (!best || tbs[i].tryHigh > best->tryHigh) {
                best = &tbs[i];
            }
        }
    }
    return best;
}

static void fh3_unwind_to_state(const FH3_FUNC_INFO *fi, DWORD64 base, void *parent_frame,
                                int32_t cur_state, int32_t target_state, int use_slot)
{
    if (!fi->dispUnwindMap) {
        return;
    }

    const FH3_UNWIND_MAP_ENTRY *umap = (const FH3_UNWIND_MAP_ENTRY *)(base + fi->dispUnwindMap);
    int64_t *slot = (use_slot && fi->dispUnwindHelp)
                        ? (int64_t *)((char *)parent_frame + fi->dispUnwindHelp)
                        : NULL;

    int32_t state = cur_state;
    while (state > target_state && state >= 0 && state < fi->maxState) {
        int32_t next_state = umap[state].toState;
        int32_t action = umap[state].action;

        if (slot) {
            *slot = next_state;
        }

        state = next_state;

        if (action) {
            vcr_call_funclet((void *)(base + action), parent_frame);
        }
    }
}

EXCEPTION_DISPOSITION __cdecl __CxxFrameHandler3(PEXCEPTION_RECORD ExceptionRecord,
                                                 PVOID EstablisherFrame, PCONTEXT ContextRecord,
                                                 PDISPATCHER_CONTEXT DispatcherContext)
{
    if (!ExceptionRecord || !DispatcherContext || !DispatcherContext->HandlerData) {
        return ExceptionContinueSearch;
    }

    DWORD64 base = DispatcherContext->ImageBase;
    uint32_t fi_rva = *(const uint32_t *)DispatcherContext->HandlerData;
    const FH3_FUNC_INFO *fi = (const FH3_FUNC_INFO *)(base + fi_rva);

    uint32_t magic = fi->magicNumber & 0x1FFFFFFFu;
    if (magic < VCR_EH_MAGIC_NUMBER1 || magic > VCR_EH_MAGIC_NUMBER3) {
        return ExceptionContinueSearch;
    }

    int32_t ip_state = fh3_ip_to_state(fi, base, DispatcherContext->ControlPc);
    const FH3_TRY_BLOCK *enclosing_tb = fh3_find_enclosing_try(fi, base, ip_state);
    void *parent_frame = EstablisherFrame;

    if (enclosing_tb && enclosing_tb->nCatches > 0) {
        const FH3_HANDLER_TYPE *hs =
            (const FH3_HANDLER_TYPE *)(base + enclosing_tb->dispHandlerArray);
        if (hs[0].dispFrame) {
            parent_frame = *(void **)((char *)EstablisherFrame + hs[0].dispFrame);
        }
    }

    int is_funclet = (parent_frame != EstablisherFrame);

    VCR_PTD *ptd = vcr_get_ptd();
    VCR_CATCH_FRAME *active_cf = NULL;
    for (VCR_CATCH_FRAME *cf = ptd->catch_top; cf; cf = cf->prev) {
        if (cf->establisher_frame == EstablisherFrame) {
            active_cf = cf;
            break;
        }
    }

    if (ExceptionRecord->ExceptionFlags & VCR_EXCEPTION_UNWIND) {
        int32_t cur_state = ip_state;

        if (!is_funclet && fi->dispUnwindHelp) {
            int64_t slot_val = *(int64_t *)((char *)parent_frame + fi->dispUnwindHelp);
            if (slot_val != -2) {
                cur_state = (int32_t)slot_val;
            }
        }

        if (active_cf && cur_state > active_cf->try_low) {
            cur_state = active_cf->try_low;
        }

        int32_t target_state = -1;

        if (ExceptionRecord->ExceptionFlags & VCR_EXCEPTION_TARGET_UNWIND) {
            if (ExceptionRecord->ExceptionCode == (DWORD)STATUS_UNWIND_CONSOLIDATE &&
                ExceptionRecord->NumberParameters >= 4) {
                target_state = (int32_t)(int64_t)ExceptionRecord->ExceptionInformation[3];
            } else if (ExceptionRecord->ExceptionCode == (DWORD)STATUS_LONGJUMP) {
                target_state = fh3_ip_to_state(fi, base, DispatcherContext->TargetIp);
            }
        } else if (is_funclet && enclosing_tb) {
            /* Unwinding a catch funclet: stop at the catch block's enclosing tryHigh */
            target_state = enclosing_tb->tryHigh;
        }

        fh3_unwind_to_state(fi, base, parent_frame, cur_state, target_state, !is_funclet);
        return ExceptionContinueSearch;
    }

    /* Search pass */
    int is_cxx = vcr_is_cxx_exception(ExceptionRecord);
    if ((fi->EHFlags & 1) && !is_cxx) {
        return ExceptionContinueSearch; /* /EHs: ignore non-C++ SEH exceptions */
    }

    int32_t search_state = active_cf ? active_cf->catch_high : ip_state;
    const VCR_THROW_INFO *ti =
        is_cxx ? (const VCR_THROW_INFO *)ExceptionRecord->ExceptionInformation[2] : NULL;
    const char *tbase = (is_cxx && ExceptionRecord->NumberParameters >= 4)
                            ? (const char *)ExceptionRecord->ExceptionInformation[3]
                            : NULL;

    if (fi->nTryBlocks && fi->dispTryBlockMap) {
        const FH3_TRY_BLOCK *tbs = (const FH3_TRY_BLOCK *)(base + fi->dispTryBlockMap);
        for (uint32_t i = 0; i < fi->nTryBlocks; i++) {
            const FH3_TRY_BLOCK *tb = &tbs[i];

            if (is_funclet && enclosing_tb) {
                /* Only search try blocks nested inside this catch funclet */
                if (tb->tryLow <= enclosing_tb->tryHigh ||
                    tb->catchHigh > enclosing_tb->catchHigh) {
                    continue;
                }
            }

            if (search_state < tb->tryLow || search_state > tb->tryHigh) {
                continue;
            }

            const FH3_HANDLER_TYPE *hs = (const FH3_HANDLER_TYPE *)(base + tb->dispHandlerArray);
            for (int32_t j = 0; j < tb->nCatches; j++) {
                const FH3_HANDLER_TYPE *h = &hs[j];
                const VCR_TYPE_DESCRIPTOR *catch_td =
                    h->dispType ? (const VCR_TYPE_DESCRIPTOR *)(base + h->dispType) : NULL;
                const VCR_CATCHABLE_TYPE *matched_ct = NULL;

                int matched = 0;

                if (!catch_td || catch_td->name[0] == '\0') {
                    matched = 1; /* catch(...) */
                } else if (is_cxx) {
                    matched = vcr_match_type(catch_td, h->adjectives, ti, tbase, &matched_ct);
                }

                if (matched) {
                    VCR_CATCH_DESC desc;
                    memset(&desc, 0, sizeof(desc));
                    desc.orig_exc = ExceptionRecord;
                    desc.orig_ctx = ContextRecord;
                    desc.establisher_frame = EstablisherFrame;
                    desc.parent_frame = parent_frame;
                    desc.handler_addr = (void *)(base + h->dispOfHandler);
                    desc.catch_slot =
                        h->dispCatchObj ? (void *)((char *)parent_frame + h->dispCatchObj) : NULL;
                    desc.catch_adj = h->adjectives;
                    desc.ct = matched_ct;
                    desc.try_low = tb->tryLow;
                    desc.catch_high = tb->catchHigh;
                    desc.is_fh4 = 0;

                    if (!is_funclet && fi->dispUnwindHelp) {
                        desc.fh3_unwind_help =
                            (int64_t *)((char *)parent_frame + fi->dispUnwindHelp);
                    }

                    vcr_transfer_to_catch(EstablisherFrame, DispatcherContext, &desc);
                }
            }
        }
    }

    if ((fi->EHFlags & 4) && !is_funclet) {
        /* noexcept function reached end of search unhandled -> std::terminate */
        __std_terminate();
    }

    return ExceptionContinueSearch;
}

/* --------------------------------------------------- FH4 (__CxxFrameHandler4) */

static uint32_t fh4_read_u32(const uint8_t **pp)
{
    const uint8_t *p = *pp;
    uint32_t v =
        (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    *pp = p + 4;
    return v;
}

static int32_t fh4_read_i32(const uint8_t **pp) { return (int32_t)fh4_read_u32(pp); }

/* FH4 compressed unsigned integer (byte-wise decode, safe against buffer under-reads). */
static uint32_t fh4_read_cuint(const uint8_t **pp)
{
    const uint8_t *p = *pp;

    uint8_t b0 = p[0];
    if ((b0 & 0x01u) == 0) {
        *pp = p + 1;
        return (uint32_t)(b0 >> 1);
    }

    if ((b0 & 0x03u) == 1) {
        uint32_t v = (uint32_t)b0 | ((uint32_t)p[1] << 8);
        *pp = p + 2;
        return v >> 2;
    }

    if ((b0 & 0x07u) == 3) {
        uint32_t v = (uint32_t)b0 | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
        *pp = p + 3;
        return v >> 3;
    }

    if ((b0 & 0x0Fu) == 7) {
        uint32_t v =
            (uint32_t)b0 | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        *pp = p + 4;
        return v >> 4;
    }

    /* low 4 bits == 0xF: next 4 bytes are a full uint32 */
    *pp = p + 1;
    return fh4_read_u32(pp);
}

typedef struct _FH4_FUNC_INFO {
    uint8_t hdr;
    uint32_t bbtFlags;
    int32_t dispUnwindMap;
    int32_t dispTryBlockMap;
    int32_t dispIPtoStateMap;
    uint32_t dispFrame;
} FH4_FUNC_INFO;

#define FH4_HDR_IS_CATCH      0x01u
#define FH4_HDR_IS_SEPARATED  0x02u
#define FH4_HDR_BBT           0x04u
#define FH4_HDR_UNWIND_MAP    0x08u
#define FH4_HDR_TRY_BLOCK_MAP 0x10u
#define FH4_HDR_EHS           0x20u
#define FH4_HDR_NOEXCEPT      0x40u

static void fh4_parse_func_info(const uint8_t *p, FH4_FUNC_INFO *out)
{
    memset(out, 0, sizeof(*out));

    out->hdr = *p++;
    if (out->hdr & FH4_HDR_BBT) {
        out->bbtFlags = fh4_read_cuint(&p);
    }

    if (out->hdr & FH4_HDR_UNWIND_MAP) {
        out->dispUnwindMap = fh4_read_i32(&p);
    }

    if (out->hdr & FH4_HDR_TRY_BLOCK_MAP) {
        out->dispTryBlockMap = fh4_read_i32(&p);
    }

    out->dispIPtoStateMap = fh4_read_i32(&p);

    if (out->hdr & FH4_HDR_IS_CATCH) {
        out->dispFrame = fh4_read_cuint(&p);
    }
}

static int32_t fh4_ip_to_state_single(const uint8_t *p, DWORD64 func_start, DWORD64 pc)
{
    uint32_t count = fh4_read_cuint(&p);
    DWORD64 cur_ip = func_start;
    int32_t state = -1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t delta = fh4_read_cuint(&p);
        uint32_t s_plus_1 = fh4_read_cuint(&p);
        cur_ip += delta;

        if (pc < cur_ip) {
            break;
        }

        state = (int32_t)s_plus_1 - 1;
    }
    return state;
}

static int32_t fh4_ip_to_state(const FH4_FUNC_INFO *fi, DWORD64 base, PRUNTIME_FUNCTION rf,
                               DWORD64 pc)
{
    if (!fi->dispIPtoStateMap) {
        return -1;
    }

    const uint8_t *p = (const uint8_t *)(base + fi->dispIPtoStateMap);

    if (!(fi->hdr & FH4_HDR_IS_SEPARATED)) {
        return fh4_ip_to_state_single(p, base + rf->BeginAddress, pc);
    }

    /* Separated IP2State map: count of { i32 funcRva, i32 dispIPMap } entries */
    uint32_t nsegs = fh4_read_cuint(&p);
    DWORD rel_begin = rf->BeginAddress;
    for (uint32_t i = 0; i < nsegs; i++) {
        uint32_t seg_rva = fh4_read_u32(&p);
        int32_t map_rva = fh4_read_i32(&p);

        if (seg_rva == rel_begin) {
            return fh4_ip_to_state_single((const uint8_t *)(base + map_rva), base + seg_rva, pc);
        }
    }
    return -1;
}

typedef struct _FH4_UW_ENTRY {
    const uint8_t *pos;
    int32_t to_state;
    uint32_t type;
    int32_t action;
    uint32_t obj_off;
} FH4_UW_ENTRY;

/* Decode FH4 unwind map up to cur_state and unwind down to target_state.
   Note: nextOffset in FH4 is a byte offset backwards from the entry's start pointer! */
static void fh4_unwind_to_state(const FH4_FUNC_INFO *fi, DWORD64 base, void *parent_frame,
                                int32_t cur_state, int32_t target_state)
{
    if (!fi->dispUnwindMap || cur_state <= target_state || cur_state < 0) {
        return;
    }

    const uint8_t *table_start = (const uint8_t *)(base + fi->dispUnwindMap);
    const uint8_t *p = table_start;

    uint32_t count = fh4_read_cuint(&p);
    if (count == 0 || (uint32_t)cur_state >= count) {
        return;
    }

    /* Decode entries [0 .. cur_state] into a small stack array (or heap if huge). */
    FH4_UW_ENTRY stack_buf[64];
    FH4_UW_ENTRY *entries = stack_buf;
    int heap_alloc = 0;

    uint32_t need = (uint32_t)cur_state + 1;
    if (need > 64) {
        entries = (FH4_UW_ENTRY *)HeapAlloc(GetProcessHeap(), 0, need * sizeof(FH4_UW_ENTRY));
        if (!entries) {
            return;
        }

        heap_alloc = 1;
    }

    for (uint32_t i = 0; i < need; i++) {
        const uint8_t *entry_pos = p;
        uint32_t val = fh4_read_cuint(&p);
        uint32_t type = val & 3u;
        uint32_t next_off = val >> 2;

        entries[i].pos = entry_pos;
        entries[i].type = type;
        entries[i].action = 0;
        entries[i].obj_off = 0;

        if (type == 1 || type == 2) {
            entries[i].action = fh4_read_i32(&p);
            entries[i].obj_off = fh4_read_cuint(&p);
        } else if (type == 3) {
            entries[i].action = fh4_read_i32(&p);
        }

        /* Resolve next_off (backwards byte offset) to target state index */
        int32_t to_st = -1;

        if (next_off > 0 && entry_pos >= table_start + next_off) {
            const uint8_t *dst = entry_pos - next_off;
            for (int32_t k = (int32_t)i - 1; k >= 0; k--) {
                if (entries[k].pos == dst) {
                    to_st = k;
                    break;
                }
            }
        }

        entries[i].to_state = to_st;
    }

    int32_t state = cur_state;
    while (state > target_state && state >= 0 && (uint32_t)state < need) {
        FH4_UW_ENTRY e = entries[state];
        state = e.to_state;

        if (e.type == 1 && e.action) {
            void *obj = (char *)parent_frame + e.obj_off;
            vcr_call_dtor((void *)(base + e.action), obj);
        } else if (e.type == 2 && e.action) {
            void *obj = *(void **)((char *)parent_frame + e.obj_off);
            vcr_call_dtor((void *)(base + e.action), obj);
        } else if (e.type == 3 && e.action) {
            vcr_call_funclet((void *)(base + e.action), parent_frame);
        }
    }

    if (heap_alloc) {
        HeapFree(GetProcessHeap(), 0, entries);
    }
}

EXCEPTION_DISPOSITION __cdecl __CxxFrameHandler4(PEXCEPTION_RECORD ExceptionRecord,
                                                 PVOID EstablisherFrame, PCONTEXT ContextRecord,
                                                 PDISPATCHER_CONTEXT DispatcherContext)
{
    if (!ExceptionRecord || !DispatcherContext || !DispatcherContext->HandlerData) {
        return ExceptionContinueSearch;
    }

    DWORD64 base = DispatcherContext->ImageBase;
    uint32_t fi_rva = *(const uint32_t *)DispatcherContext->HandlerData;
    FH4_FUNC_INFO fi;
    fh4_parse_func_info((const uint8_t *)(base + fi_rva), &fi);

    int is_catch = (fi.hdr & FH4_HDR_IS_CATCH) != 0;
    void *parent_frame =
        is_catch ? *(void **)((char *)EstablisherFrame + fi.dispFrame) : EstablisherFrame;

    int32_t ip_state =
        fh4_ip_to_state(&fi, base, DispatcherContext->FunctionEntry, DispatcherContext->ControlPc);

    VCR_PTD *ptd = vcr_get_ptd();
    VCR_CATCH_FRAME *active_cf = NULL;
    for (VCR_CATCH_FRAME *cf = ptd->catch_top; cf; cf = cf->prev) {
        if (cf->establisher_frame == EstablisherFrame) {
            active_cf = cf;
            break;
        }
    }

    if (ExceptionRecord->ExceptionFlags & VCR_EXCEPTION_UNWIND) {
        int32_t cur_state = ip_state;
        if (active_cf && cur_state > active_cf->try_low) {
            cur_state = active_cf->try_low;
        }

        while (ptd->unwound_depth > 0 &&
               ptd->unwound_frame[ptd->unwound_depth - 1] == EstablisherFrame) {
            ptd->unwound_depth--;

            if (cur_state > ptd->unwound_state[ptd->unwound_depth]) {
                cur_state = ptd->unwound_state[ptd->unwound_depth];
            }
        }

        int32_t target_state = -1;

        if (ExceptionRecord->ExceptionFlags & VCR_EXCEPTION_TARGET_UNWIND) {
            if (ExceptionRecord->ExceptionCode == (DWORD)STATUS_UNWIND_CONSOLIDATE &&
                ExceptionRecord->NumberParameters >= 4) {
                target_state = (int32_t)(int64_t)ExceptionRecord->ExceptionInformation[3];
            } else if (ExceptionRecord->ExceptionCode == (DWORD)STATUS_LONGJUMP) {
                target_state = fh4_ip_to_state(&fi, base, DispatcherContext->FunctionEntry,
                                               DispatcherContext->TargetIp);
            }
        }

        fh4_unwind_to_state(&fi, base, parent_frame, cur_state, target_state);
        return ExceptionContinueSearch;
    }

    /* Search pass */
    int is_cxx = vcr_is_cxx_exception(ExceptionRecord);
    if ((fi.hdr & FH4_HDR_EHS) && !is_cxx) {
        return ExceptionContinueSearch;
    }

    int32_t search_state = active_cf ? active_cf->catch_high : ip_state;
    const VCR_THROW_INFO *ti =
        is_cxx ? (const VCR_THROW_INFO *)ExceptionRecord->ExceptionInformation[2] : NULL;
    const char *tbase = (is_cxx && ExceptionRecord->NumberParameters >= 4)
                            ? (const char *)ExceptionRecord->ExceptionInformation[3]
                            : NULL;

    if ((fi.hdr & FH4_HDR_TRY_BLOCK_MAP) && fi.dispTryBlockMap) {
        const uint8_t *tp = (const uint8_t *)(base + fi.dispTryBlockMap);
        uint32_t ntry = fh4_read_cuint(&tp);
        DWORD64 func_start = base + DispatcherContext->FunctionEntry->BeginAddress;

        for (uint32_t i = 0; i < ntry; i++) {
            int32_t try_low = (int32_t)fh4_read_cuint(&tp);
            int32_t try_high = (int32_t)fh4_read_cuint(&tp);
            int32_t catch_high = (int32_t)fh4_read_cuint(&tp);
            int32_t disp_harr = fh4_read_i32(&tp);

            if (search_state < try_low || search_state > try_high) {
                continue;
            }

            const uint8_t *hp = (const uint8_t *)(base + disp_harr);
            uint32_t nhandlers = fh4_read_cuint(&hp);

            for (uint32_t j = 0; j < nhandlers; j++) {
                uint8_t hhdr = *hp++;
                uint32_t adj = (hhdr & 0x01u) ? fh4_read_cuint(&hp) : 0;
                int32_t disp_type = (hhdr & 0x02u) ? fh4_read_i32(&hp) : 0;
                uint32_t disp_cobj = (hhdr & 0x04u) ? fh4_read_cuint(&hp) : 0;
                int32_t disp_handler = fh4_read_i32(&hp);
                int cont_is_rva = (hhdr & 0x08u) != 0;
                int cont_count = (int)((hhdr >> 4) & 3u);

                void *cont_addrs[2] = {NULL, NULL};
                for (int c = 0; c < cont_count && c < 2; c++) {
                    if (cont_is_rva) {
                        int32_t rva = fh4_read_i32(&hp);
                        cont_addrs[c] = (void *)(base + rva);
                    } else {
                        uint32_t off = fh4_read_cuint(&hp);
                        cont_addrs[c] = (void *)(func_start + off);
                    }
                }
                /* Consume any extra continuations if cont_count == 3 */
                for (int c = 2; c < cont_count; c++) {
                    if (cont_is_rva) {
                        (void)fh4_read_i32(&hp);
                    } else {
                        (void)fh4_read_cuint(&hp);
                    }
                }

                const VCR_TYPE_DESCRIPTOR *catch_td =
                    disp_type ? (const VCR_TYPE_DESCRIPTOR *)(base + disp_type) : NULL;
                const VCR_CATCHABLE_TYPE *matched_ct = NULL;

                int matched = 0;

                if (!catch_td || catch_td->name[0] == '\0') {
                    matched = 1;
                } else if (is_cxx) {
                    matched = vcr_match_type(catch_td, adj, ti, tbase, &matched_ct);
                }

                if (matched) {
                    VCR_CATCH_DESC desc;
                    memset(&desc, 0, sizeof(desc));
                    desc.orig_exc = ExceptionRecord;
                    desc.orig_ctx = ContextRecord;
                    desc.establisher_frame = EstablisherFrame;
                    desc.parent_frame = parent_frame;
                    desc.handler_addr = (void *)(base + disp_handler);
                    desc.catch_slot = disp_cobj ? (void *)((char *)parent_frame + disp_cobj) : NULL;
                    desc.catch_adj = adj;
                    desc.ct = matched_ct;
                    desc.try_low = try_low;
                    desc.catch_high = catch_high;
                    desc.is_fh4 = 1;
                    desc.cont_addr[0] = cont_addrs[0];
                    desc.cont_addr[1] = cont_addrs[1];
                    desc.cont_count = cont_count;
                    vcr_transfer_to_catch(EstablisherFrame, DispatcherContext, &desc);
                }
            }
        }
    }

    if ((fi.hdr & FH4_HDR_NOEXCEPT) && !is_catch) {
        __std_terminate();
    }

    return ExceptionContinueSearch;
}

/* --------------------------------------------------- Auxiliary C++ EH APIs */

int __cdecl __CxxDetectRethrow(void *e)
{
    if (!e) {
        return 0;
    }

    PEXCEPTION_RECORD rec = *(PEXCEPTION_RECORD *)e;
    if (vcr_is_cxx_exception(rec) && rec->ExceptionInformation[2] == 0) {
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
    if (!vcr_is_cxx_exception(rec)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const VCR_TYPE_DESCRIPTOR *td = (const VCR_TYPE_DESCRIPTOR *)pType;
    const VCR_THROW_INFO *ti = (const VCR_THROW_INFO *)rec->ExceptionInformation[2];
    const char *tbase =
        rec->NumberParameters >= 4 ? (const char *)rec->ExceptionInformation[3] : NULL;

    const VCR_CATCHABLE_TYPE *ct = NULL;
    if (!vcr_match_type(td, (uint32_t)adjectives, ti, tbase, &ct)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (pBuildObj && ct) {
        vcr_build_catch_object(pBuildObj, (uint32_t)adjectives,
                               (void *)rec->ExceptionInformation[1], ct, tbase);
    }

    return EXCEPTION_EXECUTE_HANDLER;
}

int __cdecl __CxxQueryExceptionSize(void) { return (int)sizeof(EXCEPTION_RECORD); }

int __cdecl __CxxRegisterExceptionObject(void *pExcept, void *pStorage)
{
    VCR_PTD *ptd = vcr_get_ptd();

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
    VCR_PTD *ptd = vcr_get_ptd();
    PEXCEPTION_RECORD cur = ptd->cur_exc;

    PEXCEPTION_RECORD *save = (PEXCEPTION_RECORD *)pStorage;
    if (save) {
        ptd->cur_exc = save[0];
        ptd->cur_ctx = (PCONTEXT)save[1];
    }

    if (!rethrow && cur) {
        vcr_destroy_cxx_obj(cur);
    }
}

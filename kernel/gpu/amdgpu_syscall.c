/* amdgpu_syscall.c -- the system calls of petragpu.dll, temperature guard.
 */
#include "amdgpu_int.h"
#include "gui.h"

#if AMDGPU_DIAG
#define CTX_VRAM_BASE 0x0000010000000000ull /* Simulation GPU VA window for VRAM */
#define CTX_HOST_BASE 0x0000020000000000ull /* Simulation GPU VA window for Host */
#endif

#define FENCE_MEC_FLAG          PETRAGPU_FENCE_MEC_FLAG
#define FENCE_GFX_FLAG          PETRAGPU_FENCE_GFX_FLAG
#define GPU_CS_MAX_IBS          16u
#define GPU_MAX_PROC_CTXS       4
#define GPU_MAX_PROC_VMIDS      4
#define GPU_MAX_PROC_PINS       2048u
#define GPU_MAX_PROC_GART_BYTES (64ull << 20) /* per-process VMID 1..7 GART cap */
#define GPU_DISP_VRAM_RESERVE   (128ull << 20)

/* Top 16 MB of each VMID 1..7 context's 47-bit canonical low GPUVM address space
   (0x0000_7FFF_FF00_0000..0x0000_7FFF_FFFF_FFFF; bit 47 must stay 0 on GFX10.3)
   is reserved for kernel-owned read-only/executable PM4 IBs (4 x 512 KB scratch IBs
   + 32 x 448 KB compiled user IBs). Ring-3 cannot map or write this range. */
#define GPU_VM_USER_LIMIT      ((1ull << 47) - (16ull << 20))
#define GPU_VM_KIB_BASE        GPU_VM_USER_LIMIT
#define GPU_CTX_SCRATCH_IB_SZ  (GPU_CTX_SCRATCH_IB_PAGES * PAGE_SIZE)
#define GPU_CTX_USER_IB_BASE   (GPU_VM_KIB_BASE + (u64)GPU_CTX_SCRATCH_IBS * GPU_CTX_SCRATCH_IB_SZ)
#define GPU_CTX_USER_IB_STRIDE (448ull << 10)
#define GPU_VM_PIN_TAG         (1ull << 48)
typedef char gpu_kib_window_fit
    [(GPU_CTX_USER_IB_BASE + (u64)MAX_CTX_IBS * GPU_CTX_USER_IB_STRIDE <= (1ull << 47)) ? 1 : -1];

GpuCtx *s_ctxs[MAX_GPU_CTXS];
int s_vmid0_allow_all; /* local-only kernel shell opt-in ('gpu vmid0 allow') */
#define GPU_CTX_PAGES    ((sizeof(GpuCtx) + PAGE_SIZE - 1) / PAGE_SIZE)
#define GPU_PINS_PAGES   ((sizeof(GpuCtxPin) * MAX_CTX_PINS + PAGE_SIZE - 1) / PAGE_SIZE)
#define GPU_VRAMS_PAGES  ((sizeof(GpuCtxVram) * MAX_CTX_VRAM + PAGE_SIZE - 1) / PAGE_SIZE)
#define GPU_VMAPS_PAGES  ((sizeof(GpuCtxVmap) * MAX_CTX_VMAPS + PAGE_SIZE - 1) / PAGE_SIZE)
#define GPU_VMMAPS_PAGES ((sizeof(GpuCtxVmMap) * MAX_CTX_VMMAPS + PAGE_SIZE - 1) / PAGE_SIZE)

/* Serializes context creation/teardown, VM/VRAM/GART table updates, and ring
   submissions across sched_sleep() calls. Never held across user-memory
   accesses (kernel.h:755) or PetraGpuWaitFence*. */
KMutex s_gpu_mtx;

typedef struct GpuVmidQuarantine {
    u8 active;
    u8 has_sdma;
    u8 has_mec;
    u8 has_gfx;
    u8 sticky_fail; /* 1 if barrier fence could not be emitted */
    u32 sdma_fence;
    u64 mec_fence;
    u64 gfx_fence;
} GpuVmidQuarantine;

static GpuVmidQuarantine s_vmid_quarantine[8];

/* CAPGPU-1 & CAPGPU-2:
   - Process-level unrecoverable quarantine lives directly on Process.gpu_quarantined
     (no fixed table that can fill and fail open).
   - Timed-out NC VmUnmap host pins are tracked individually with their barrier fences
     in s_pin_quarantine[] and unpinned automatically once their fences signal. If the
     pin quarantine table is full, we fail CLOSED by setting owner->gpu_quarantined = 1. */
#define MAX_GPU_PIN_QUARANTINE 128
typedef struct GpuPinQuarantine {
    int used;
    int pin_id;
    Process *owner;
    u32 pid;
    u8 has_mec;
    u8 has_gfx;
    u64 mec_seq;
    u64 gfx_seq;
} GpuPinQuarantine;
static GpuPinQuarantine s_pin_quarantine[MAX_GPU_PIN_QUARANTINE];
static u32 s_ctx_gen;

static void gpu_quarantine_proc(Process *p)
{
    if (!p) {
        return;
    }

    if (!p->gpu_quarantined) {
        p->gpu_quarantined = 1;
        kprintf("amdgpu: quarantined pid %u (%s); user pages will not be freed on exit\n", p->pid,
                p->name);
    }
}

/* Reap any timed-out VmUnmap pins whose GL2 barrier fences have now completed.
   Non-blocking (0 ms fence poll). Safe with or without s_gpu_mtx under the BKL. */
static void gpu_reap_quarantined_pins(void)
{
    for (int i = 0; i < MAX_GPU_PIN_QUARANTINE; i++) {
        GpuPinQuarantine *q = &s_pin_quarantine[i];
        if (!q->used) {
            continue;
        }

        if (q->has_mec && !mec0_wait_fence_ex(q->mec_seq, 0u, 1, 0)) {
            continue;
        }

        if (q->has_gfx && !gfx0_wait_fence_ex(q->gfx_seq, 0u, 1, 0)) {
            continue;
        }

        if (q->pin_id) {
            vm_unpin(q->pin_id);
        }

        if (q->owner && q->owner->pid == q->pid && q->owner->gpu_quar_pins) {
            q->owner->gpu_quar_pins--;
        }

        memset(q, 0, sizeof *q);
    }
}

/* Record an individual timed-out VmUnmap pin so it can be unpinned once its barrier
   fences complete. Fails closed (sets owner->gpu_quarantined = 1) if table is full.
   Always charges own->gpu_quar_pins so per-process pin caps still bound held DMA pins. */
static void gpu_quarantine_pin(Process *own, int pin_id, u8 has_mec, u64 mec_seq, u8 has_gfx,
                               u64 gfx_seq)
{
    gpu_reap_quarantined_pins();

    if (own) {
        own->gpu_quar_pins++;
    }

    if (!pin_id || (!has_mec && !has_gfx)) {
        gpu_quarantine_proc(own);
        return;
    }

    for (int i = 0; i < MAX_GPU_PIN_QUARANTINE; i++) {
        if (!s_pin_quarantine[i].used) {
            s_pin_quarantine[i].used = 1;
            s_pin_quarantine[i].pin_id = pin_id;
            s_pin_quarantine[i].owner = own;
            s_pin_quarantine[i].pid = own ? own->pid : 0u;
            s_pin_quarantine[i].has_mec = has_mec;
            s_pin_quarantine[i].has_gfx = has_gfx;
            s_pin_quarantine[i].mec_seq = mec_seq;
            s_pin_quarantine[i].gfx_seq = gfx_seq;
            return;
        }
    }
    gpu_quarantine_proc(own);
}

/* Returns 1 if c is currently blocked by an unfinished quarantine barrier. */
static int gpu_ctx_is_quarantined(GpuCtx *c)
{
    if (!c) {
        return 0;
    }

    if (c->quar_sticky) {
        return 1;
    }

    if (c->quar_mec_seq && !mec0_wait_fence_ex(c->quar_mec_seq, 0u, 1, 0)) {
        return 1;
    }

    c->quar_mec_seq = 0;

    if (c->quar_gfx_seq && !gfx0_wait_fence_ex(c->quar_gfx_seq, 0u, 1, 0)) {
        return 1;
    }

    c->quar_gfx_seq = 0;
    return 0;
}

int amdgpu_proc_is_quarantined(Process *p)
{
    if (!p) {
        return 0;
    }

    gpu_reap_quarantined_pins();

    if (p->gpu_quarantined) {
        return 1;
    }

    for (int i = 0; i < MAX_GPU_PIN_QUARANTINE; i++) {
        if (s_pin_quarantine[i].used && s_pin_quarantine[i].owner == p &&
            s_pin_quarantine[i].pid == p->pid) {
            return 1;
        }
    }
    return 0;
}

static int gpu_proc_has_vmid0_ctx(const Process *p);

/* Re-check whether VMID v's quarantine fences have now completed.
   Clears quarantine if all barrier fences have passed. Caller holds s_gpu_mtx. */
static int gpu_vmid_quarantine_active(u32 v)
{
    if (v >= 8u || !s_vmid_quarantine[v].active) {
        return 0;
    }

    GpuVmidQuarantine *q = &s_vmid_quarantine[v];
    if (q->sticky_fail) {
        return 1;
    }

    if (q->has_sdma && (!s_host_fence_va || !sdma0_wait_host_fence_ex(q->sdma_fence, 0u, 1, 0))) {
        return 1;
    }

    if (q->has_mec && !mec0_wait_fence_ex(q->mec_fence, 0u, 1, 0)) {
        return 1;
    }

    if (q->has_gfx && !gfx0_wait_fence_ex(q->gfx_fence, 0u, 1, 0)) {
        return 1;
    }

    memset(q, 0, sizeof *q);

    if (v == 0u && s_gpu_owner_proc && !gpu_proc_has_vmid0_ctx(s_gpu_owner_proc)) {
        s_gpu_owner_proc = NULL;
    }

    return 0;
}

int amdgpu_has_quarantined_vmid(void)
{
    gpu_reap_quarantined_pins();
    for (u32 v = 0; v < 8u; v++) {
        if (gpu_vmid_quarantine_active(v)) {
            return 1;
        }
    }
    for (int i = 0; i < MAX_GPU_PIN_QUARANTINE; i++) {
        if (s_pin_quarantine[i].used) {
            return 1;
        }
    }
    return 0;
}

int amdgpu_has_active_ctx(void)
{
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (s_ctxs[i]) {
            return 1;
        }
    }
    return 0;
}

static u32 gpu_alloc_vmid(void)
{
    for (u32 v = 1u; v < 8u; v++) {
        if (gpu_vmid_quarantine_active(v)) {
            continue;
        }

        int used = 0;
        for (int i = 0; i < MAX_GPU_CTXS; i++) {
            if (s_ctxs[i] && s_ctxs[i]->vmid == v) {
                used = 1;
                break;
            }
        }

        if (!used) {
            return v;
        }
    }
    return 0u;
}

static int gpu_proc_has_vmid0_ctx(const Process *p)
{
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (s_ctxs[i] && s_ctxs[i]->used && s_ctxs[i]->vmid == 0u && s_ctxs[i]->owner == p) {
            return 1;
        }
    }
    return 0;
}

static int gpu_proc_ctx_count(const Process *p)
{
    int n = 0;
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (s_ctxs[i] && s_ctxs[i]->used && s_ctxs[i]->owner == p) {
            n++;
        }
    }
    return n;
}

static int gpu_proc_vmid_count(const Process *p)
{
    int n = 0;
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (s_ctxs[i] && s_ctxs[i]->used && s_ctxs[i]->vmid >= 1u && s_ctxs[i]->vmid < 8u &&
            s_ctxs[i]->owner == p) {
            n++;
        }
    }
    return n;
}

static u32 gpu_proc_pin_count(const Process *p)
{
    u32 n = p ? p->gpu_quar_pins : 0u;
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (s_ctxs[i] && s_ctxs[i]->used && s_ctxs[i]->owner == p) {
            n += s_ctxs[i]->pin_count;
        }
    }
    return n;
}

static u64 gpu_proc_gart_bytes(const Process *p)
{
    u64 bytes = 0;
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        GpuCtx *c = s_ctxs[i];
        if (!c || !c->used || c->owner != p || c->vmid == 0u || !c->pins) {
            continue;
        }

        for (int j = 0; j < MAX_CTX_PINS; j++) {
            if (c->pins[j].used) {
                bytes += c->pins[j].npages * PAGE_SIZE;
            }
        }
    }
    return bytes;
}

/* Rate-limit ring-3-reachable GPU limit/denial logs to once per 5 s (RULES 5). */
static int gpu_log_allow(int *logged, u64 *tick, u32 *sup)
{
    if (!*logged || g_ticks - *tick >= 5000u) {
        *logged = 1;
        *tick = g_ticks;
        return 1;
    }

    (*sup)++;
    return 0;
}

/* PetraGpuSubmitBatch copies the ring-3 descriptor array once into a kernel
   buffer, validates the copy and emits from the copy (RULES 3.3). One buffer is
   kept in s_batch_buf between calls; a thread that enters while another thread
   holds it (the holder can sleep in mec0_ensure_space) allocates its own. The
   kept buffer is freed when the last GPU context is destroyed. */
#define GPU_BATCH_MAX 2048u
#define GPU_BATCH_BUF_PAGES \
    (((u64)GPU_BATCH_MAX * sizeof(PetraGpuDispatchAbi) + PAGE_SIZE - 1) / PAGE_SIZE)
static PetraGpuDispatchAbi *s_batch_buf;

static void ctx_free_arrays(GpuCtx *c)
{
    if (c->pins) {
        pages_free(c->pins, GPU_PINS_PAGES);
        c->pins = NULL;
    }

    if (c->vrams) {
        pages_free(c->vrams, GPU_VRAMS_PAGES);
        c->vrams = NULL;
    }

    if (c->vmaps) {
        pages_free(c->vmaps, GPU_VMAPS_PAGES);
        c->vmaps = NULL;
    }

    if (c->vmmaps) {
        pages_free(c->vmmaps, GPU_VMMAPS_PAGES);
        c->vmmaps = NULL;
    }

    if (c->sim_vram) {
        pages_free(c->sim_vram, GPU_ALLOC_PAGES);
        c->sim_vram = NULL;
    }
}

static int ctx_alloc_arrays(GpuCtx *c, int need_vmmaps, int need_sim_vram)
{
    c->pins = (GpuCtxPin *)pages_alloc(GPU_PINS_PAGES, 1);
    c->vrams = (GpuCtxVram *)pages_alloc(GPU_VRAMS_PAGES, 1);
    c->vmaps = (GpuCtxVmap *)pages_alloc(GPU_VMAPS_PAGES, 1);

    if (need_vmmaps) {
        c->vmmaps = (GpuCtxVmMap *)pages_alloc(GPU_VMMAPS_PAGES, 1);
    }

    if (need_sim_vram) {
        c->sim_vram = (AmdVramAlloc *)pages_alloc(GPU_ALLOC_PAGES, 1);
    }

    if (!c->pins || !c->vrams || !c->vmaps || (need_vmmaps && !c->vmmaps) ||
        (need_sim_vram && !c->sim_vram)) {
        ctx_free_arrays(c);
        return 0;
    }

    return 1;
}

static int ctx_range_valid(const GpuCtx *c, u64 va, u64 bytes)
{
    if (!bytes || va + bytes < va) {
        return 0;
    }

    for (int i = 0; i < MAX_CTX_VRAM; i++) {
        if (c->vrams[i].used && va >= c->vrams[i].gpu_va &&
            va + bytes <= c->vrams[i].gpu_va + c->vrams[i].size) {
            return 1;
        }
    }
    for (int i = 0; i < MAX_CTX_PINS; i++) {
        if (c->pins[i].used && !c->pins[i].draining && va >= c->pins[i].gpu_va &&
            va + bytes <= c->pins[i].gpu_va + c->pins[i].npages * PAGE_SIZE) {
            return 1;
        }
    }
    return 0;
}

static GpuCtx *ctx_lookup(u64 h)
{
    if (h < 1 || h > MAX_GPU_CTXS) {
        return NULL;
    }

    GpuCtx *c = s_ctxs[h - 1];
    if (!c || !c->used || c->dying || c->owner != g_proc) {
        return NULL;
    }

    if (s_guard_on) { /* every GPU call of a program counts as work */
        s_guard_last_work = g_ticks;

        if (s_guard_floor_idle) {
            sched_wake(&s_guard_on);
        }
    }

    return c;
}

/* Caller holds s_gpu_mtx. Unlocks s_gpu_mtx across ring drains and VRAM zeroing,
   then re-acquires s_gpu_mtx before returning. Returns 1 if the last context was
   destroyed and the caller should stop the SMU temperature guard after unlocking. */
static int ctx_destroy_locked(int slot, int unpin_live)
{
    GpuCtx *c = s_ctxs[slot];
    if (!c || !c->used || c->dying) {
        return 0;
    }

    c->dying = 1;
    int live = c->live;
    u32 destroyed_vmid = c->vmid;
    Process *destroyed_owner = c->owner;

    /* Detach any WM Vulkan swapchain surfaces bound to this context before draining rings. */
    int detached = wm_gpu_detach(c, 0, ~0ull);

    /* GPUSYS-2: emit a fresh barrier fence on every ring this context submitted to
       (covering unfenced VMID 0 submits) before releasing s_gpu_mtx to drain. */
    u8 need_sdma = 0, need_mec = 0, need_gfx = 0;
    u32 sdma_seq = 0;
    u64 mec_seq = 0, gfx_seq = 0;
    int sdma_ok = 1, mec_ok = 1, gfx_ok = 1;

    if (live) {
        if (c->used_sdma) {
            sdma_seq = (s_sdma_ready && !s_sdma_failed) ? sdma0_emit_barrier_fence() : 0u;
            if (sdma_seq) {
                need_sdma = 1;
            } else {
                sdma_ok = 0;
            }
        }

        if (c->used_mec) {
            mec_seq = (s_mec_ready && !s_mec_failed) ? mec0_emit_barrier_fence() : 0ull;
            if (mec_seq) {
                need_mec = 1;
            } else {
                mec_ok = 0;
            }
        }

        if (c->used_gfx) {
            gfx_seq = (s_gfx_ready && !s_gfx_failed) ? gfx0_emit_barrier_fence() : 0ull;
            if (gfx_seq) {
                need_gfx = 1;
            } else {
                gfx_ok = 0;
            }
        }
    }

    /* GPUSYS-4: release s_gpu_mtx across up-to-15 s ring drains so the compositor
       and other GPU users do not stall while c->dying keeps this slot/VMID pinned. */
    if (need_sdma || need_mec || need_gfx) {
        kmutex_unlock(&s_gpu_mtx);

        if (need_sdma && !sdma0_wait_host_fence_ex(sdma_seq, 5000, 1, 0)) {
            sdma_ok = 0;
        }

        if (need_mec && !mec0_wait_fence_ex(mec_seq, 5000, 1, 0)) {
            mec_ok = 0;
        }

        if (need_gfx && !gfx0_wait_fence_ex(gfx_seq, 5000, 1, 0)) {
            gfx_ok = 0;
        }

        kmutex_lock(&s_gpu_mtx);
    }

    int drain_ok = sdma_ok && mec_ok && gfx_ok;

    c->used = 0;

    if (live && !drain_ok && destroyed_vmid < 8u) {
        gpu_quarantine_proc(destroyed_owner);
        GpuVmidQuarantine *q = &s_vmid_quarantine[destroyed_vmid];
        memset(q, 0, sizeof *q);
        q->active = 1;

        if (!sdma_ok) {
            if (need_sdma) {
                q->has_sdma = 1;
                q->sdma_fence = sdma_seq;
            } else {
                q->sticky_fail = 1;
            }

            if (destroyed_vmid == 0u) {
                ring_mark_failed(&s_sdma_failed, "SDMA0", "VMID0 teardown drain timeout");
            }
        }

        if (!mec_ok) {
            if (need_mec) {
                q->has_mec = 1;
                q->mec_fence = mec_seq;
            } else {
                q->sticky_fail = 1;
            }

            if (destroyed_vmid == 0u) {
                ring_mark_failed(&s_mec_failed, "MEC0", "VMID0 teardown drain timeout");
            }
        }

        if (!gfx_ok) {
            if (need_gfx) {
                q->has_gfx = 1;
                q->gfx_fence = gfx_seq;
            } else {
                q->sticky_fail = 1;
            }

            if (destroyed_vmid == 0u) {
                ring_mark_failed(&s_gfx_failed, "GFX0", "VMID0 teardown drain timeout");
            }
        }

        kprintf(
            "amdgpu: VMID %u quarantined after teardown drain timeout (sdma=%d mec=%d gfx=%d)\n",
            destroyed_vmid, sdma_ok, mec_ok, gfx_ok);
    }

    if (c->fence_uva) {
        if (unpin_live && g_proc == c->owner) {
            vm_unmap(c->fence_uva, 1);
        }

        c->fence_uva = 0;
    }

    if (c->vmaps) {
        for (int i = 0; i < MAX_CTX_VMAPS; i++) {
            if (!c->vmaps[i].used) {
                continue;
            }

            if (unpin_live && g_proc == c->owner) {
                vm_unmap(c->vmaps[i].user_va, c->vmaps[i].npages);
            }

            c->vmaps[i].used = 0;
        }
    }

    int tlb_ok = 1;

    if (c->vmid >= 1u && c->vmid < 8u) {
        if (c->live && s_vmid_pdb2_pa[c->vmid] == c->vm.pdb2_pa) {
            if (drain_ok) {
                if (!amdgpu_vmid_disable(c->vmid)) {
                    gpu_mark_all_rings_failed("VMID teardown TLB flush timeout");
                    tlb_ok = 0;
                }
            } else {
                /* GPUSYS-3: keep translation enabled pointing at an empty zeroed 4 KB PD
                   so stale waves fault cleanly instead of running untranslated. */
                if (!amdgpu_vmid_set_empty_pd(c->vmid)) {
                    gpu_mark_all_rings_failed("VMID quarantine empty PD TLB flush timeout");
                    tlb_ok = 0;
                }
            }
        }

        if (c->vmmaps) {
            for (int i = 0; i < MAX_CTX_VMMAPS; i++) {
                if (!c->vmmaps[i].used) {
                    continue;
                }

                gpuvm_unmap(&c->vm, c->vmmaps[i].gpu_va, c->vmmaps[i].npages);

                if (c->vmmaps[i].is_user && c->vmmaps[i].pin_id) {
                    if (unpin_live && drain_ok && tlb_ok) {
                        vm_unpin(c->vmmaps[i].pin_id);
                    } else if (c->live && unpin_live && destroyed_owner) {
                        destroyed_owner->gpu_quar_pins++;
                    }
                }

                c->vmmaps[i].used = 0;
            }
        }

        for (int i = 0; i < GPU_CTX_SCRATCH_IBS; i++) {
            if (!c->kib_cpu[i]) {
                continue;
            }

            gpuvm_unmap(&c->vm, GPU_VM_KIB_BASE + (u64)i * GPU_CTX_SCRATCH_IB_SZ,
                        GPU_CTX_SCRATCH_IB_PAGES);

            if (drain_ok && tlb_ok) {
                dma_free(c->kib_cpu[i], GPU_CTX_SCRATCH_IB_PAGES);
            }

            c->kib_cpu[i] = NULL;
            c->kib_pa[i] = 0;
            c->kib_fence[i] = 0;
        }
        for (int i = 0; i < MAX_CTX_IBS; i++) {
            if (!c->ibs[i].used) {
                continue;
            }

            gpuvm_unmap(&c->vm, c->ibs[i].gpu_va, c->ibs[i].npages);

            if (drain_ok && tlb_ok) {
                dma_free(c->ibs[i].cpu, c->ibs[i].npages);
            }

            c->ibs[i].used = 0;
        }

        if (drain_ok && tlb_ok) {
            gpuvm_destroy(&c->vm);
        } else if (c->live) {
            gpu_quarantine_proc(destroyed_owner);
        }
    }

    for (int i = 0; i < MAX_CTX_IBS; i++) {
        if (!c->ibs[i].used) {
            continue;
        }

        int gart_ok = 1;

        if (c->live) {
            gart_ok = amdgpu_gart_unmap(c->ibs[i].gart_off, c->ibs[i].npages);
            if (!gart_ok) {
                gpu_mark_all_rings_failed("IB teardown GART TLB flush timeout");
                tlb_ok = 0;
            } else if (drain_ok && s_live_gart) {
                vram_free(s_live_gart, c->ibs[i].gart_off, c->ibs[i].npages * GPU_PAGE_SIZE);
            }
        }

#if AMDGPU_DIAG
        else if (c->vmid == 0u) {
            gpuvm_unmap(&c->vm, c->ibs[i].gpu_va, c->ibs[i].npages);
        }
#endif
        if (drain_ok && gart_ok) {
            dma_free(c->ibs[i].cpu, c->ibs[i].npages);
        }

        c->ibs[i].used = 0;
    }

    if (c->pins) {
        for (int i = 0; i < MAX_CTX_PINS; i++) {
            if (!c->pins[i].used) {
                continue;
            }

            int gart_ok = 1;

            if (c->live) {
                gart_ok = amdgpu_gart_unmap(c->pins[i].gart_off, c->pins[i].npages);
                if (!gart_ok) {
                    gpu_mark_all_rings_failed("Pin teardown GART TLB flush timeout");
                    tlb_ok = 0;
                } else if (sdma_ok && s_live_gart) {
                    vram_free(s_live_gart, c->pins[i].gart_off, c->pins[i].npages * GPU_PAGE_SIZE);
                }
            }

#if AMDGPU_DIAG
            else if (c->vmid == 0u) {
                gpuvm_unmap(&c->vm, c->pins[i].gpu_va, c->pins[i].npages);
            }
#endif
            if (unpin_live && drain_ok && gart_ok && c->pins[i].pin_id) {
                vm_unpin(c->pins[i].pin_id);
            } else if (c->live && c->pins[i].pin_id && (!drain_ok || !gart_ok)) {
                if (unpin_live && destroyed_owner) {
                    destroyed_owner->gpu_quar_pins++;
                }

                gpu_quarantine_proc(destroyed_owner);
            }

            c->pins[i].used = 0;
        }
    }

    GpuCtxVram *live_vrams = NULL;

    if (c->vrams) {
        if (live) {
            live_vrams = c->vrams;
            c->vrams = NULL;
            s_vram_reclaim_busy++;
        } else {
            for (int i = 0; i < MAX_CTX_VRAM; i++) {
                if (!c->vrams[i].used) {
                    continue;
                }

                if (c->sim_vram) {
#if AMDGPU_DIAG
                    if (c->vmid == 0u) {
                        gpuvm_unmap(&c->vm, c->vrams[i].gpu_va, c->vrams[i].size / GPU_PAGE_SIZE);
                    }
#endif
                    vram_free(c->sim_vram, c->vrams[i].vram_pa, c->vrams[i].size);
                }

                c->vrams[i].used = 0;
            }
        }
    }

#if AMDGPU_DIAG
    if (!live) {
        amdring_free(&c->sdma);

        if (c->vmid == 0u) {
            gpuvm_destroy(&c->vm);
        }
    }
#endif

    ctx_free_arrays(c);
    pages_free(c, GPU_CTX_PAGES);
    s_ctxs[slot] = NULL;
    gpu_reap_quarantined_pins();

    if (destroyed_vmid == 0u && s_gpu_owner_proc == destroyed_owner &&
        !gpu_proc_has_vmid0_ctx(destroyed_owner)) {
        /* If VMID 0 drain failed while process is alive, keep s_gpu_owner_proc set
           alongside s_vmid_quarantine[0]. On process exit (!unpin_live), clear the
           Process* to avoid a dangling pointer while s_vmid_quarantine[0] blocks reuse. */
        if (drain_ok || !unpin_live) {
            s_gpu_owner_proc = NULL;
        }
    }

    if (live_vrams) {
        int any_pres = 0;
        for (int i = 0; i < MAX_CTX_VRAM; i++) {
            if (live_vrams[i].used && live_vrams[i].presented) {
                any_pres = 1;
                break;
            }
        }
        kmutex_unlock(&s_gpu_mtx);

        int comp_ok = (detached || any_pres) ? amdgpu_disp_wait_comp(500) : 1;
        if (!comp_ok || !drain_ok || !tlb_ok) {
            static int s_ctx_comp_leak_logged;

            if (!s_ctx_comp_leak_logged) {
                s_ctx_comp_leak_logged = 1;
                kprintf("amdgpu: ctx teardown drain/comp incomplete; withholding VRAM\n");
            }

            kmutex_lock(&s_gpu_mtx);
            for (int i = 0; i < MAX_CTX_VRAM; i++) {
                if (live_vrams[i].used) {
                    gpu_withhold_vram_locked(live_vrams[i].visible, live_vrams[i].vram_pa,
                                             live_vrams[i].size);
                }
            }
            kmutex_unlock(&s_gpu_mtx);
        } else {
            for (int i = 0; i < MAX_CTX_VRAM; i++) {
                if (!live_vrams[i].used) {
                    continue;
                }

                int zok = sdma0_zero_vram_unlocked(live_vrams[i].vram_pa, live_vrams[i].size);
                kmutex_lock(&s_gpu_mtx);

                if (zok) {
                    AmdVramAlloc *al = live_vrams[i].visible ? s_live_vram_vis : s_live_vram_hi;
                    if (al) {
                        vram_free(al, live_vrams[i].vram_pa, live_vrams[i].size);
                    }
                } else {
                    gpu_withhold_vram_locked(live_vrams[i].visible, live_vrams[i].vram_pa,
                                             live_vrams[i].size);
                }

                kmutex_unlock(&s_gpu_mtx);
            }
            gpu_retry_withheld_vram();
        }

        pages_free(live_vrams, GPU_VRAMS_PAGES);
        kmutex_lock(&s_gpu_mtx);
        s_vram_reclaim_busy--;
    }

    int stop_guard = 0;

    if (!amdgpu_has_active_ctx()) {
        if (s_vram_reclaim_busy == 0) {
            gpu_maybe_free_allocators_locked();
        }

        if (s_batch_buf) {
            pages_free(s_batch_buf, GPU_BATCH_BUF_PAGES);
            s_batch_buf = NULL;
        }

        if (s_smu_boost_active) {
            stop_guard = 1;
        }
    }

    return stop_guard;
}

void gpu_proc_exit(Process *p)
{
    if (!p) {
        return;
    }

    if (s_smu_owner && s_smu_owner_proc == p) { /* killed while it talked to the SMU */
        s_smu_depth = 1;
        smu_leave();
    }

    int stop_guard = 0;
    kmutex_lock(&s_gpu_mtx);
    for (;;) {
        int found = -1;
        for (int i = 0; i < MAX_GPU_CTXS; i++) {
            if (s_ctxs[i] && s_ctxs[i]->used && !s_ctxs[i]->dying && s_ctxs[i]->owner == p) {
                found = i;
                break;
            }
        }

        if (found < 0) {
            break;
        }

        stop_guard |= ctx_destroy_locked(found, 0);
    }

    if (s_gpu_owner_proc == p && !gpu_proc_has_vmid0_ctx(p)) {
        s_gpu_owner_proc = NULL;
    }

    gpu_reap_quarantined_pins();
    for (int i = 0; i < MAX_GPU_PIN_QUARANTINE; i++) {
        if (s_pin_quarantine[i].used && s_pin_quarantine[i].owner == p) {
            gpu_quarantine_proc(p);
            s_pin_quarantine[i].owner = NULL;
        }
    }
    kmutex_unlock(&s_gpu_mtx);

    if (stop_guard) {
        gpu_guard_stop();
    }
}

u64 PetraGpuGetInfo(u64 *a)
{
    u64 dst = a[0], sz = a[1];
    if (sz < sizeof(PetraGpuInfoAbi) || !w32_uok(dst, sizeof(PetraGpuInfoAbi), 1)) {
        return 0;
    }

    AmdGpuInfo hw;
    amdgpu_probe(&hw);
    PetraGpuInfoAbi out;
    memset(&out, 0, sizeof out);
    out.size = sizeof out;
    out.present = (u32)hw.present;

    if (hw.present) {
        out.vendor_id = hw.pci.vendor;
        out.device_id = hw.pci.device;
        out.is_navi21 = (u16)hw.is_navi21;
        out.has_rebar = (u16)hw.has_rebar;
        out.pcie_gen = hw.pcie_gen;
        out.pcie_width = hw.pcie_width;
        out.rebar_cur_mb = hw.rebar_cur_mb;
        out.reserved = s_smu_boost_active ? 1u : 0u;
        out.vram_size = (amdgpu_hw_probe() && s_vram_total_bytes >= hw.vram_size)
                            ? s_vram_total_bytes
                            : hw.vram_size;
        out.mmio_size = hw.mmio_size;
        out.doorbell_size = hw.doorbell_size;
        kstrlcpy(out.name, hw.name ? hw.name : "AMD GPU", sizeof out.name);
    } else {
#if AMDGPU_DIAG
        out.vram_size = 16ull << 30; /* 16 GB RX 6900 XT simulation mode */
        kstrlcpy(out.name, "RX 6900 XT (Simulation / No Hardware)", sizeof out.name);
#else
        out.vram_size = 0;
        kstrlcpy(out.name, "No AMD GPU", sizeof out.name);
#endif
    }

    memcpy((void *)dst, &out, sizeof out);
    return 1;
}

u64 PetraGpuQueryMem(u64 *a)
{
    u64 dst = a[0], sz = a[1];
    if (sz < sizeof(PetraGpuMemStatAbi) || !w32_uok(dst, sizeof(PetraGpuMemStatAbi), 1)) {
        return 0;
    }

    AmdGpuInfo hw;
    amdgpu_probe(&hw);
    PetraGpuMemStatAbi out;
    memset(&out, 0, sizeof out);
    out.size = sizeof out;

    if (hw.present && hw.is_supported) {
        if (!s_vram_total_bytes) {
            (void)amdgpu_hw_probe();
        }

        out.live = 1u;
        kstrlcpy(out.name, hw.name ? hw.name : "AMD GPU", sizeof out.name);
        kmutex_lock(&s_gpu_mtx);
        u64 vtot = s_vram_total_bytes ? s_vram_total_bytes : hw.vram_size;
        out.vram_total = vtot;

        if (s_live_vram_vis || s_live_vram_hi) {
            out.vram_free = (s_live_vram_vis ? s_live_vram_vis->free_bytes : 0ull) +
                            (s_live_vram_hi ? s_live_vram_hi->free_bytes : 0ull);
            u64 best = 0;
            const u64 a2m = 2ull << 20;
            const AmdVramAlloc *als[2] = {s_live_vram_hi, s_live_vram_vis};
            for (int k = 0; k < 2; k++) {
                const AmdVramAlloc *al = als[k];
                if (!al) {
                    continue;
                }

                for (u32 j = 0; j < al->nfree; j++) {
                    u64 lo = (al->free_list[j].addr + a2m - 1ull) & ~(a2m - 1ull);

                    u64 hi = al->free_list[j].addr + al->free_list[j].size;
                    if (hi > lo && (hi - lo) > best) {
                        best = hi - lo;
                    }
                }
            }

            if (amdgpu_disp_is_active()) {
                u64 cap = out.vram_free > GPU_DISP_VRAM_RESERVE
                              ? (out.vram_free - GPU_DISP_VRAM_RESERVE)
                              : 0ull;
                if (best > cap) {
                    best = cap;
                }
            }

            out.vram_max_alloc = best & ~(a2m - 1ull);
        } else {
            u64 rsv = LIVE_VRAM_MIN_OFF + LIVE_VRAM_TOP_RSV;
            out.vram_free = vtot > rsv ? vtot - rsv : 0ull;
            u64 vmax = vtot > LIVE_VRAM_TOP_RSV ? vtot - LIVE_VRAM_TOP_RSV : 0ull;

            u64 vis_end = s_hw_info.vram_size;
            if (vis_end > vmax) {
                vis_end = vmax;
            }

            u64 vis_sz = vis_end > LIVE_VRAM_MIN_OFF ? (vis_end - LIVE_VRAM_MIN_OFF) : 0ull;
            u64 hi_start = vis_end > LIVE_VRAM_MIN_OFF ? vis_end : LIVE_VRAM_MIN_OFF;
            u64 hi_sz = vmax > hi_start ? (vmax - hi_start) : 0ull;
            u64 best = hi_sz > vis_sz ? hi_sz : vis_sz;

            if (amdgpu_disp_is_active()) {
                u64 cap = out.vram_free > GPU_DISP_VRAM_RESERVE
                              ? (out.vram_free - GPU_DISP_VRAM_RESERVE)
                              : 0ull;
                if (best > cap) {
                    best = cap;
                }
            }

            out.vram_max_alloc = best & ~((2ull << 20) - 1ull);
        }

        out.vram_used = vtot > out.vram_free ? vtot - out.vram_free : 0ull;
        for (int i = 0; i < MAX_GPU_CTXS; i++) {
            GpuCtx *c = s_ctxs[i];
            if (!c || !c->owner || !c->vrams) {
                continue;
            }

            u64 csum = 0;
            for (int j = 0; j < MAX_CTX_VRAM; j++) {
                if (c->vrams[j].used) {
                    csum += c->vrams[j].size;
                }
            }

            if (!csum) {
                continue;
            }

            out.vram_app += csum;
            u32 pid = c->owner->pid;
            u32 slot = out.nprocs;
            for (u32 k = 0; k < out.nprocs; k++) {
                if (out.proc_pid[k] == pid) {
                    slot = k;
                    break;
                }
            }

            if (slot == out.nprocs && out.nprocs < PETRAGPU_MEMSTAT_MAX_PROCS) {
                out.proc_pid[slot] = pid;
                out.nprocs++;
            }

            if (slot < PETRAGPU_MEMSTAT_MAX_PROCS) {
                out.proc_vram[slot] += csum;
            }
        }
        kmutex_unlock(&s_gpu_mtx);
    } else {
        (void)gpudev_query_nv_mem_stat(&out);
    }

    if (!w32_uok(dst, sizeof(PetraGpuMemStatAbi), 1)) {
        return 0;
    }

    memcpy((void *)dst, &out, sizeof out);
    return 1;
}

u64 PetraGpuGetHwInfo(u64 *a)
{
    u64 dst = a[0], sz = a[1];
    if (sz < sizeof(PetraGpuHwInfoAbi) || !w32_uok(dst, sizeof(PetraGpuHwInfoAbi), 1)) {
        return 0;
    }

    AmdGpuInfo hw;
    memset(&hw, 0, sizeof hw);
    amdgpu_probe(&hw);

    if (hw.present && hw.is_supported) {
        (void)amdgpu_hw_probe();
    }

    PetraGpuHwInfoAbi out;
    memset(&out, 0, sizeof out);
    amdgpu_query_hw_info(&out);

    if (out.live) {
        u64 vtot = s_vram_total_bytes;
        u64 vmax = (vtot > LIVE_VRAM_TOP_RSV) ? (vtot - LIVE_VRAM_TOP_RSV) : 0;

        u64 vis_end = s_hw_info.vram_size;
        if (vis_end > vmax) {
            vis_end = vmax;
        }

        out.vram_vis_size = (vis_end > LIVE_VRAM_MIN_OFF) ? (vis_end - LIVE_VRAM_MIN_OFF) : 0;

        u64 host_budget = (mm_total_pages() * PAGE_SIZE) / 2ull;
        if (host_budget > (8ull << 30)) {
            host_budget = 8ull << 30;
        }

        out.gart_size = host_budget;
    } else {
        out.vram_vis_size = 128ull << 20;
        out.gart_size = 512ull << 20;
    }

    memcpy((void *)dst, &out, sizeof out);
    return 1;
}

u64 PetraGpuCreateContext(u64 *a)
{
    (void)a;

    /* GPUSYS-1 / SEC-1 / DISP-1: VMID 0 grants kernel-equivalent GPU memory access;
       restrict to allow-listed untainted ramdisk executables unless locally opted in
       via 'gpu vmid0 allow'. */
    if (!s_vmid0_allow_all && !proc_has_trust_cap(g_proc, TRUST_CAP_VMID0)) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf(
                "amdgpu: PetraGpuCreateContext denied for pid %u (%s): VMID0 restricted to "
                "allow-listed system compute tools (run 'gpu vmid0 allow' locally to override)%s\n",
                g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?",
                s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        w32_set_err(ERROR_ACCESS_DENIED);
        return 0;
    }

    int start_guard = 0;
    u64 handle = 0;

    kmutex_lock(&s_gpu_mtx);

    if (s_gpu_quiesced) {
        goto deny;
    }

    if (gpu_vmid_quarantine_active(0u)) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateContext denied for pid %u (%s): VMID0 quarantined "
                    "pending teardown drain%s\n",
                    g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?",
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    /* VMID0 requires exclusive GPU ownership: deny if another process owns VMID0 or any VMID 1..7.
     */
    if (s_gpu_owner_proc && s_gpu_owner_proc != g_proc) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateContext denied for pid %u (%s): VMID0 owned by pid %u "
                    "(%s)%s\n",
                    g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?", s_gpu_owner_proc->pid,
                    s_gpu_owner_proc->name, s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (s_ctxs[i] && s_ctxs[i]->used && s_ctxs[i]->owner != g_proc) {
            static int s_l;
            static u64 s_t;
            static u32 s_s;

            if (gpu_log_allow(&s_l, &s_t, &s_s)) {
                kprintf("amdgpu: PetraGpuCreateContext denied for pid %u (%s): GPU active in pid "
                        "%u (vmid %u)%s\n",
                        g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?",
                        s_ctxs[i]->owner ? s_ctxs[i]->owner->pid : 0u, s_ctxs[i]->vmid,
                        s_s ? " (rate-limited)" : "");
                s_s = 0;
            }

            goto deny;
        }
    }
    for (u32 v = 1u; v < 8u; v++) {
        if (gpu_vmid_quarantine_active(v)) {
            static int s_l;
            static u64 s_t;
            static u32 s_s;

            if (gpu_log_allow(&s_l, &s_t, &s_s)) {
                kprintf("amdgpu: PetraGpuCreateContext denied for pid %u (%s): VMID %u quarantined "
                        "pending teardown drain%s\n",
                        g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?", v,
                        s_s ? " (rate-limited)" : "");
                s_s = 0;
            }

            goto deny;
        }
    }

    if (gpu_proc_ctx_count(g_proc) >= GPU_MAX_PROC_CTXS) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateContext denied for pid %u (%s): per-process context "
                    "limit reached (%d)%s\n",
                    g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?", GPU_MAX_PROC_CTXS,
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    int slot = -1;
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (!s_ctxs[i]) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateContext: context table full (MAX_GPU_CTXS=%d)%s\n",
                    MAX_GPU_CTXS, s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    GpuCtx *c = (GpuCtx *)pages_alloc(GPU_CTX_PAGES, 1);
    if (!c) {
        goto deny;
    }

    AmdGpuInfo hw;
    memset(&hw, 0, sizeof hw);

    int has_hw = amdgpu_probe(&hw) && hw.is_supported;
    if (has_hw) {
        if (!amdgpu_live_ensure(0) || !ctx_alloc_arrays(c, 0, 0)) {
            pages_free(c, GPU_CTX_PAGES);
            goto deny;
        }

        c->live = 1;
        c->vmid = 0;
    } else {
#if AMDGPU_DIAG
        if (!ctx_alloc_arrays(c, 0, 1) || !gpuvm_create(&c->vm) || !amdring_alloc(&c->sdma, 1024)) {
            amdring_free(&c->sdma);
            gpuvm_destroy(&c->vm);
            ctx_free_arrays(c);
            pages_free(c, GPU_CTX_PAGES);
            goto deny;
        }

        vram_init(c->sim_vram, 0, 16ull << 30);
        c->host_next = CTX_HOST_BASE;
        c->vmid = 0;
#else
        pages_free(c, GPU_CTX_PAGES);
        goto deny;
#endif
    }

    c->used = 1;
    c->gen = ++s_ctx_gen;
    c->owner = g_proc;
    s_ctxs[slot] = c;
    s_gpu_owner_proc = g_proc;

    if (c->live && s_smu_boost_active) {
        start_guard = 1;
    }

    handle = (u64)(slot + 1);
deny:
    kmutex_unlock(&s_gpu_mtx);

    if (!handle) {
        return 0;
    }

    /* Under 'gpu boost' the GFXCLK floor is pinned while a live compute context exists, and the
       temperature guard watches it (gpu_guard_*); both end when the last context is gone. */
    if (start_guard) {
        gpu_guard_start();
    }

    return handle;
}

u64 PetraGpuCreateVmContext(u64 *a)
{
    u64 flags = a[0];
    if (flags != 0) {
        return 0;
    }

    int start_guard = 0;
    u64 handle = 0;
    kmutex_lock(&s_gpu_mtx);

    if (s_gpu_quiesced) {
        goto deny;
    }

    if (gpu_vmid_quarantine_active(0u)) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateVmContext denied for pid %u (%s): VMID0 quarantined "
                    "pending teardown drain%s\n",
                    g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?",
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    if (s_gpu_owner_proc && s_gpu_owner_proc != g_proc) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateVmContext denied for pid %u (%s): VMID0 owned by pid %u "
                    "(%s)%s\n",
                    g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?", s_gpu_owner_proc->pid,
                    s_gpu_owner_proc->name, s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    if (gpu_proc_ctx_count(g_proc) >= GPU_MAX_PROC_CTXS ||
        gpu_proc_vmid_count(g_proc) >= GPU_MAX_PROC_VMIDS) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateVmContext denied for pid %u (%s): per-process limit "
                    "reached (%d ctx / %d vmid)%s\n",
                    g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?", GPU_MAX_PROC_CTXS,
                    GPU_MAX_PROC_VMIDS, s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    u32 vmid = gpu_alloc_vmid();
    if (!vmid) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateVmContext denied: all VMIDs 1..7 active%s\n",
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    int slot = -1;
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (!s_ctxs[i]) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuCreateVmContext: context table full (MAX_GPU_CTXS=%d)%s\n",
                    MAX_GPU_CTXS, s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        goto deny;
    }

    GpuCtx *c = (GpuCtx *)pages_alloc(GPU_CTX_PAGES, 1);
    if (!c) {
        goto deny;
    }

    AmdGpuInfo hw;
    memset(&hw, 0, sizeof hw);

    int has_hw = amdgpu_probe(&hw) && hw.is_supported;
    if (has_hw) {
        /* Bring up SDMA0 + MEC0; GFX0 initializes lazily on first PETRAGPU_RING_GFX
           SubmitCs so pure-compute workloads (e.g. petrallm) do not depend on GFX0. */
        if (!amdgpu_live_ensure(0) || !ctx_alloc_arrays(c, 1, 0) || !gpuvm_create(&c->vm)) {
            gpuvm_destroy(&c->vm);
            ctx_free_arrays(c);
            pages_free(c, GPU_CTX_PAGES);
            goto deny;
        }

        c->live = 1;
        c->vmid = vmid;

        if (!amdgpu_vmid_set_pd(vmid, c->vm.pdb2_pa)) {
            gpu_mark_all_rings_failed("CreateVmContext VMID TLB flush timeout");
            /* Retain c->vm page tables & quarantine VMID so hardware cannot walk freed pages. */
            s_vmid_quarantine[vmid].active = 1;
            s_vmid_quarantine[vmid].sticky_fail = 1;
            ctx_free_arrays(c);
            pages_free(c, GPU_CTX_PAGES);
            goto deny;
        }
    } else {
#if AMDGPU_DIAG
        if (!ctx_alloc_arrays(c, 1, 1) || !gpuvm_create(&c->vm) || !amdring_alloc(&c->sdma, 1024)) {
            amdring_free(&c->sdma);
            gpuvm_destroy(&c->vm);
            ctx_free_arrays(c);
            pages_free(c, GPU_CTX_PAGES);
            goto deny;
        }

        vram_init(c->sim_vram, LIVE_VRAM_MIN_OFF, (16ull << 30) - LIVE_VRAM_MIN_OFF);
        c->host_next = CTX_HOST_BASE;
        c->vmid = vmid;
#else
        pages_free(c, GPU_CTX_PAGES);
        goto deny;
#endif
    }

    c->used = 1;
    c->gen = ++s_ctx_gen;
    c->owner = g_proc;
    s_ctxs[slot] = c;

    if (c->live && s_smu_boost_active) {
        start_guard = 1;
    }

    handle = (u64)(slot + 1);
deny:
    kmutex_unlock(&s_gpu_mtx);

    if (!handle) {
        return 0;
    }

    if (start_guard) {
        gpu_guard_start();
    }

    return handle;
}

u64 PetraGpuDestroyContext(u64 *a)
{
    u64 h = a[0];
    kmutex_lock(&s_gpu_mtx);

    if (!ctx_lookup(h)) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int stop_guard = ctx_destroy_locked((int)(h - 1), 1);
    kmutex_unlock(&s_gpu_mtx);

    if (stop_guard) {
        gpu_guard_stop();
    }

    return 1;
}

static u64 gpu_alloc_vram_sys(u64 h, u64 size, u64 align, int want_vis, int require_vmid, u64 out_u)
{
    if (!size || (align && (align & (align - 1))) || !w32_uok(out_u, 8, 1)) {
        return 0;
    }

    size = (size + GPU_PAGE_SIZE - 1) & ~(GPU_PAGE_SIZE - 1);
    if (!size) {
        return 0;
    }

    u64 use_align = align ? align : ((size >= (2ull << 20)) ? (2ull << 20) : 65536ull);

    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c || (require_vmid && (c->vmid < 1u || c->vmid >= 8u))) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int vslot = -1;
    for (int i = 0; i < MAX_CTX_VRAM; i++) {
        if (!c->vrams[i].used) {
            vslot = i;
            break;
        }
    }

    if (vslot < 0) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: VRAM table full (MAX_CTX_VRAM=%d)%s\n", MAX_CTX_VRAM,
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    u64 vpa = 0;
    int from_vis = 0;

    if (c->live) {
        /* GPUSYS-6: preserve 128 MB of VRAM headroom for compositor mirrors when GPU display is
         * active. */
        if (amdgpu_disp_is_active()) {
            u64 total_free = (s_live_vram_vis ? s_live_vram_vis->free_bytes : 0ull) +
                             (s_live_vram_hi ? s_live_vram_hi->free_bytes : 0ull);
            if (total_free < size || total_free - size < GPU_DISP_VRAM_RESERVE) {
                static int s_l;
                static u64 s_t;
                static u32 s_s;

                if (gpu_log_allow(&s_l, &s_t, &s_s)) {
                    kprintf("amdgpu: VRAM alloc (%llu B) denied for pid %u: preserving %llu MB "
                            "display headroom (free=%llu MB)%s\n",
                            size, g_proc ? g_proc->pid : 0u, GPU_DISP_VRAM_RESERVE >> 20,
                            total_free >> 20, s_s ? " (rate-limited)" : "");
                    s_s = 0;
                }

                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }
        }

        if (want_vis) {
            if (!s_live_vram_vis || !vram_alloc(s_live_vram_vis, size, use_align, &vpa)) {
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            from_vis = 1;
        } else if (s_live_vram_hi && vram_alloc(s_live_vram_hi, size, use_align, &vpa)) {
            from_vis = 0;
        } else if (s_live_vram_vis && vram_alloc(s_live_vram_vis, size, use_align, &vpa)) {
            from_vis = 1;
        } else {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        /* Zero isolated VMID 1..7 allocations before handing to ring-3 (pre-boot/WM data). */
        if (c->vmid >= 1u) {
            s_vram_reclaim_busy++;
            kmutex_unlock(&s_gpu_mtx);
            int zok = sdma0_zero_vram_unlocked(vpa, size);
            kmutex_lock(&s_gpu_mtx);
            s_vram_reclaim_busy--;
            c = ctx_lookup(h);
            vslot = -1;

            if (zok && c && c->live && c->vmid >= 1u) {
                for (int i = 0; i < MAX_CTX_VRAM; i++) {
                    if (!c->vrams[i].used) {
                        vslot = i;
                        break;
                    }
                }
            }

            if (vslot < 0) {
                gpu_withhold_vram_locked(from_vis, vpa, size);
                gpu_maybe_free_allocators_locked();
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }
        }
    } else {
#if AMDGPU_DIAG
        if (!c->sim_vram || !vram_alloc(c->sim_vram, size, use_align, &vpa)) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        from_vis = want_vis ? 1 : 0;
#else
        kmutex_unlock(&s_gpu_mtx);
        return 0;
#endif
    }

    u64 gva = vpa;

    if (c->vmid == 0u) {
        if (c->live) {
            gva = s_fb_start + vpa;
        } else {
#if AMDGPU_DIAG
            gva = CTX_VRAM_BASE + vpa;

            u64 pte = GPU_PTE_READ | GPU_PTE_WRITE | GPU_PTE_EXE | GPU_PTE_MTYPE_NV10(GPU_MTYPE_NC);
            if (!gpuvm_map_vram(&c->vm, gva, vpa, size / GPU_PAGE_SIZE, pte)) {
                vram_free(c->sim_vram, vpa, size);
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }
#else
            kmutex_unlock(&s_gpu_mtx);
            return 0;
#endif
        }
    }

    c->vrams[vslot].used = 1;
    c->vrams[vslot].visible = from_vis;
    c->vrams[vslot].presented = 0;
    c->vrams[vslot].gpu_va = gva;
    c->vrams[vslot].vram_pa = vpa;
    c->vrams[vslot].size = size;
    kmutex_unlock(&s_gpu_mtx);

    if (!w32_uok(out_u, 8, 1)) {
        return 0;
    }

    *(u64 *)out_u = gva;
    return 1;
}

u64 PetraGpuAllocVram(u64 *a) { return gpu_alloc_vram_sys(a[0], a[1], a[2], 0, 0, a[3]); }

u64 PetraGpuAllocVramEx(u64 *a)
{
    if (a[3] & ~((u64)PETRAGPU_ALLOC_VRAM_VIS)) {
        return 0;
    }

    return gpu_alloc_vram_sys(a[0], a[1], a[2], (a[3] & PETRAGPU_ALLOC_VRAM_VIS) != 0, 1, a[4]);
}

u64 PetraGpuFreeVram(u64 *a)
{
    u64 h = a[0], key = a[1];
    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    for (int i = 0; i < MAX_CTX_VRAM; i++) {
        if (!c->vrams[i].used) {
            continue;
        }

        if (c->vrams[i].gpu_va != key && c->vrams[i].vram_pa != key) {
            continue;
        }

        u64 vpa = c->vrams[i].vram_pa;
        u64 sz = c->vrams[i].size;

        /* Auto-unmap any CPU BAR0 mappings inside this VRAM allocation. */
        if (c->vmaps) {
            for (int j = 0; j < MAX_CTX_VMAPS; j++) {
                if (!c->vmaps[j].used) {
                    continue;
                }

                u64 m0 = c->vmaps[j].vram_off;

                u64 m1 = m0 + c->vmaps[j].npages * PAGE_SIZE;
                if (m0 < vpa + sz && m1 > vpa) {
                    vm_unmap(c->vmaps[j].user_va, c->vmaps[j].npages);
                    c->vmaps[j].used = 0;
                }
            }
        }

        /* Auto-unmap any lingering VMID PTEs targeting this VRAM allocation. */
        if (c->vmid >= 1u && c->vmid < 8u && c->vmmaps) {
            int unmapped_any = 0;
            for (int j = 0; j < MAX_CTX_VMMAPS; j++) {
                if (!c->vmmaps[j].used || c->vmmaps[j].is_user) {
                    continue;
                }

                u64 m0 = c->vmmaps[j].vram_pa;

                u64 m1 = m0 + c->vmmaps[j].npages * GPU_PAGE_SIZE;
                if (m0 < vpa + sz && m1 > vpa) {
                    gpuvm_unmap(&c->vm, c->vmmaps[j].gpu_va, c->vmmaps[j].npages);
                    c->vmmaps[j].used = 0;
                    unmapped_any = 1;
                }
            }

            if (unmapped_any && c->live) {
                if (!amdgpu_flush_gcvm_tlb(c->vmid)) {
                    gpu_mark_all_rings_failed("FreeVram VMID TLB flush timeout");
                } else {
                    s_vmid_dirty[c->vmid] = 0;
                }
            }
        }

        /* Detach any WM Vulkan swapchain bound to this VRAM span. */
        int detached = wm_gpu_detach(c, vpa, sz);
        int need_comp_wait = detached || c->vrams[i].presented;
        int live = c->live;
        int vis = c->vrams[i].visible;

        if (!live) {
#if AMDGPU_DIAG
            if (c->vmid == 0u) {
                gpuvm_unmap(&c->vm, c->vrams[i].gpu_va, sz / GPU_PAGE_SIZE);
            }

            if (c->sim_vram) {
                vram_free(c->sim_vram, vpa, sz);
            }
#endif
            c->vrams[i].used = 0;
            kmutex_unlock(&s_gpu_mtx);
            return 1;
        }

        c->vrams[i].used = 0;
        s_vram_reclaim_busy++;
        kmutex_unlock(&s_gpu_mtx);

        int reclaim_ok = 1;

        if (need_comp_wait && !amdgpu_disp_wait_comp(500)) {
            static int s_free_comp_leak_logged;

            if (!s_free_comp_leak_logged) {
                s_free_comp_leak_logged = 1;
                kprintf("amdgpu: FreeVram compositor wait timed out; withholding VRAM 0x%llx (%llu "
                        "B)\n",
                        vpa, sz);
            }

            reclaim_ok = 0;
        }

        if (reclaim_ok && !sdma0_zero_vram_unlocked(vpa, sz)) {
            reclaim_ok = 0;
        }

        kmutex_lock(&s_gpu_mtx);

        if (reclaim_ok) {
            AmdVramAlloc *al = vis ? s_live_vram_vis : s_live_vram_hi;
            if (al) {
                vram_free(al, vpa, sz);
            }
        } else {
            gpu_withhold_vram_locked(vis, vpa, sz);
        }

        kmutex_unlock(&s_gpu_mtx);

        if (reclaim_ok) {
            gpu_retry_withheld_vram();
        }

        kmutex_lock(&s_gpu_mtx);
        s_vram_reclaim_busy--;
        gpu_maybe_free_allocators_locked();
        kmutex_unlock(&s_gpu_mtx);
        return 1;
    }
    kmutex_unlock(&s_gpu_mtx);
    return 0;
}

u64 PetraGpuMapVram(u64 *a)
{
    u64 h = a[0], vram_off = a[1], size = a[2], out_uva = a[3];

    if (!size || size > ~0ull - (PAGE_SIZE - 1ull) || (vram_off & 0xFFFull) ||
        !w32_uok(out_uva, 8, 1)) {
        return 0;
    }

    u64 npages = (size + PAGE_SIZE - 1) / PAGE_SIZE;

    u64 bytes = npages * PAGE_SIZE;
    if (vram_off + bytes < vram_off) {
        return 0;
    }

    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    /* Verify [vram_off, vram_off + bytes) is inside an owned CPU-visible VRAM allocation. */
    int found = 0;
    for (int i = 0; i < MAX_CTX_VRAM; i++) {
        if (c->vrams[i].used && c->vrams[i].visible && vram_off >= c->vrams[i].vram_pa &&
            vram_off + bytes <= c->vrams[i].vram_pa + c->vrams[i].size) {
            found = 1;
            break;
        }
    }

    if (!found || (c->live && (!s_hw_info.vram_bar || vram_off + bytes > s_hw_info.vram_size)) ||
        (IS_WOW64 && vram_off + bytes > WOW64_GPU_VRAM_MAP_SIZE)) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    /* Reject overlapping maps and find a free vmap slot. */
    int mslot = -1;
    for (int i = 0; i < MAX_CTX_VMAPS; i++) {
        if (!c->vmaps[i].used) {
            if (mslot < 0) {
                mslot = i;
            }

            continue;
        }

        u64 m0 = c->vmaps[i].vram_off;

        u64 m1 = m0 + c->vmaps[i].npages * PAGE_SIZE;
        if (vram_off < m1 && vram_off + bytes > m0) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }
    }

    if (mslot < 0) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: BAR0 vmap table full (MAX_CTX_VMAPS=%d)%s\n", MAX_CTX_VMAPS,
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    u64 uva = GPU_VRAM_MAP_AREA + vram_off;

    int mapped = c->live ? vm_map_phys(uva, s_hw_info.vram_bar + vram_off, npages,
                                       PTE_W | PTE_NX | VM_CACHE_WC)
                         : vm_map(uva, npages, PTE_W | PTE_NX);
    if (!mapped) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    /* OPTGPU-5: invalidate HDP read cache on BAR0 VRAM map so map-after-wait
       readbacks always observe fresh GPU writes even if WaitFenceEx(0) was skipped. */
    if (c->live) {
        amdgpu_hdp_invalidate();
    }

    c->vmaps[mslot].used = 1;
    c->vmaps[mslot].vram_off = vram_off;
    c->vmaps[mslot].user_va = uva;
    c->vmaps[mslot].npages = npages;
    kmutex_unlock(&s_gpu_mtx);

    if (!w32_uok(out_uva, 8, 1)) {
        return 0;
    }

    *(u64 *)out_uva = IS_WOW64 ? (u64)(u32)uva : uva;
    return 1;
}

u64 PetraGpuUnmapVram(u64 *a)
{
    u64 h = a[0], uva = a[1];

    if (!uva) {
        return 0;
    }

    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    for (int i = 0; i < MAX_CTX_VMAPS; i++) {
        if (c->vmaps[i].used && c->vmaps[i].user_va == uva) {
            vm_unmap(uva, c->vmaps[i].npages);
            c->vmaps[i].used = 0;
            kmutex_unlock(&s_gpu_mtx);
            return 1;
        }
    }
    kmutex_unlock(&s_gpu_mtx);
    return 0;
}

static u64 vm_flags_to_pte(u64 flags)
{
    u64 pte = GPU_PTE_READ;

    if (flags & PETRAGPU_VM_WRITE) {
        pte |= GPU_PTE_WRITE;
    }

    if (flags & PETRAGPU_VM_EXE) {
        pte |= GPU_PTE_EXE;
    }

    pte |= GPU_PTE_MTYPE_NV10((flags & PETRAGPU_VM_UC) ? GPU_MTYPE_UC : GPU_MTYPE_NC);
    return pte;
}

static int vmmap_find_free_and_check(const GpuCtx *c, u64 gpu_va, u64 bytes)
{
    if (!c->vmmaps || !bytes || (gpu_va & 0xFFFull)) {
        return -1;
    }

    if (gpu_va + bytes < gpu_va || gpu_va + bytes > GPU_VM_USER_LIMIT) {
        return -1;
    }

    int slot = -1;
    for (int i = 0; i < MAX_CTX_VMMAPS; i++) {
        if (!c->vmmaps[i].used) {
            if (slot < 0) {
                slot = i;
            }

            continue;
        }

        u64 m0 = c->vmmaps[i].gpu_va;

        u64 m1 = m0 + c->vmmaps[i].npages * GPU_PAGE_SIZE;
        if (gpu_va < m1 && gpu_va + bytes > m0) {
            return -1;
        }
    }

    if (slot < 0) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: VMID1 mapping table full (MAX_CTX_VMMAPS=%d)%s\n", MAX_CTX_VMMAPS,
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }
    }

    return slot;
}

u64 PetraGpuVmMapVram(u64 *a)
{
    u64 h = a[0], gpu_va = a[1], vram_off = a[2], size = a[3], flags = a[4];

    if (!size || (gpu_va & 0xFFFull) || (vram_off & 0xFFFull)) {
        return 0;
    }

    if (flags & ~(u64)(PETRAGPU_VM_WRITE | PETRAGPU_VM_EXE | PETRAGPU_VM_UC)) {
        return 0;
    }

    u64 npages = (size + GPU_PAGE_SIZE - 1) / GPU_PAGE_SIZE;

    u64 bytes = npages * GPU_PAGE_SIZE;
    if (vram_off + bytes < vram_off) {
        return 0;
    }

    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c || c->vmid < 1u || c->vmid >= 8u) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    /* Verify [vram_off, vram_off + bytes) lies inside an owned VRAM allocation. */
    int owned = 0;
    for (int i = 0; i < MAX_CTX_VRAM; i++) {
        if (c->vrams[i].used && vram_off >= c->vrams[i].vram_pa &&
            vram_off + bytes <= c->vrams[i].vram_pa + c->vrams[i].size) {
            owned = 1;
            break;
        }
    }

    if (!owned) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int mslot = vmmap_find_free_and_check(c, gpu_va, bytes);
    if (mslot < 0) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    u64 phys_vram = (c->live ? s_vram_base_off : 0ull) + vram_off;
    if (!gpuvm_map_vram(&c->vm, gpu_va, phys_vram, npages, vm_flags_to_pte(flags))) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    c->vmmaps[mslot].used = 1;
    c->vmmaps[mslot].is_user = 0;
    c->vmmaps[mslot].pin_id = 0;
    c->vmmaps[mslot].gpu_va = gpu_va;
    c->vmmaps[mslot].vram_pa = vram_off;
    c->vmmaps[mslot].npages = npages;
    c->vmmaps[mslot].vm_flags = flags;

    if (c->live) {
        s_vmid_dirty[c->vmid] = 1;
    }

    kmutex_unlock(&s_gpu_mtx);
    return 1;
}

u64 PetraGpuVmMapUser(u64 *a)
{
    u64 h = a[0], gpu_va = a[1], user_va = a[2], size = a[3], flags = a[4];

    if (!size || (gpu_va & 0xFFFull) || (user_va & 0xFFFull)) {
        return 0;
    }

    if (flags & ~(u64)(PETRAGPU_VM_WRITE | PETRAGPU_VM_EXE | PETRAGPU_VM_UC)) {
        return 0;
    }

    u64 npages = (size + GPU_PAGE_SIZE - 1) / GPU_PAGE_SIZE;
    u64 bytes = npages * GPU_PAGE_SIZE;

    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c || c->vmid < 1u || c->vmid >= 8u) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int mslot = vmmap_find_free_and_check(c, gpu_va, bytes);
    if (mslot < 0) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    if (gpu_proc_pin_count(g_proc) >= GPU_MAX_PROC_PINS) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuVmMapUser denied for pid %u: per-process GPU pin limit "
                    "reached (%u)%s\n",
                    g_proc ? g_proc->pid : 0u, GPU_MAX_PROC_PINS, s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int pin_id = vm_pin(user_va, npages, (flags & PETRAGPU_VM_WRITE) ? 1 : 0);
    if (!pin_id) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    if (!gpuvm_map_user(&c->vm, gpu_va, g_proc->as, user_va, npages, vm_flags_to_pte(flags))) {
        vm_unpin(pin_id);
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    c->vmmaps[mslot].used = 1;
    c->vmmaps[mslot].is_user = 1;
    c->vmmaps[mslot].pin_id = pin_id;
    c->vmmaps[mslot].gpu_va = gpu_va;
    c->vmmaps[mslot].vram_pa = 0;
    c->vmmaps[mslot].npages = npages;
    c->vmmaps[mslot].vm_flags = flags;
    c->pin_count++;

    if (c->live) {
        s_vmid_dirty[c->vmid] = 1;
    }

    kmutex_unlock(&s_gpu_mtx);
    return 1;
}

u64 PetraGpuVmUnmap(u64 *a)
{
    u64 h = a[0], gpu_va = a[1], size = a[2];

    if (gpu_va & 0xFFFull) {
        return 0;
    }

    u64 want_pages = size ? ((size + GPU_PAGE_SIZE - 1) / GPU_PAGE_SIZE) : 0;

    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c || c->vmid < 1u || c->vmid >= 8u || !c->vmmaps) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    for (int i = 0; i < MAX_CTX_VMMAPS; i++) {
        if (!c->vmmaps[i].used || c->vmmaps[i].gpu_va != gpu_va) {
            continue;
        }

        if (want_pages && c->vmmaps[i].npages != want_pages) {
            continue;
        }

        int is_user = c->vmmaps[i].is_user;
        int pin_id = c->vmmaps[i].pin_id;
        u64 npages = c->vmmaps[i].npages;
        int live = c->live;
        u32 vmid = c->vmid;
        u32 cgen = c->gen;
        Process *own = c->owner;
        u8 used_mec = c->used_mec;
        u8 used_gfx = c->used_gfx;
        u64 last_mec_seq = c->last_mec_seq;
        u64 last_gfx_seq = c->last_gfx_seq;
        u64 pte0 = is_user ? gpuvm_lookup(&c->vm, gpu_va) : 0ull;
        int is_uc = (((pte0 >> AMDGPU_PTE_MTYPE_NV10_SHIFT) & 7ull) == GPU_MTYPE_UC);
        /* CAPGPU-3: only emit/wait a GL2 WB+INV barrier on rings where this context
           actually has uncompleted submissions (end-of-IB RELEASE_MEM already flushes
           GL2 on completed submissions). */
        int mec_busy = (live && is_user && pin_id && !is_uc && used_mec &&
                        (!last_mec_seq || !mec0_wait_fence_ex(last_mec_seq, 0u, 1, 0)));
        int gfx_busy = (live && is_user && pin_id && !is_uc && used_gfx &&
                        (!last_gfx_seq || !gfx0_wait_fence_ex(last_gfx_seq, 0u, 1, 0)));
        int need_gl2 = (mec_busy || gfx_busy);

        gpu_reap_quarantined_pins();
        gpuvm_unmap(&c->vm, gpu_va, npages);

        if (live) {
            /* Flush VMID TLB immediately before unpinning host RAM; if flush times
               out, keep the host pages pinned, quarantine process, and mark rings failed. */
            if (!amdgpu_flush_gcvm_tlb(vmid)) {
                gpu_mark_all_rings_failed("VmUnmap VMID TLB flush timeout");

                if (is_user && pin_id) {
                    c->quar_sticky = 1;
                    gpu_quarantine_proc(own);
                }

                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            s_vmid_dirty[vmid] = 0;
        }

        c->vmmaps[i].used = 0;

        /* OPTGPU-1 / CAPGPU-1..3 / CAPGPU-8: for GL2-cached (MTYPE_NC) host mappings
           with in-flight work, emit a GL2 WB+INV barrier on each busy ring and wait
           before unpinning. On timeout, quarantine this pin (with its barrier fence)
           so it is unpinned once the fence passes, or fail closed on Process. */
        if (need_gl2) {
            if (gpu_ctx_is_quarantined(c)) {
                /* Emit fresh barriers on each busy ring without waiting so we never unpin
                   before a newly-busy ring's GL2 flush passes; transfer pin accounting to
                   own->gpu_quar_pins so one process cannot bypass AMDGPU_MAX_PROC_PINS. */
                if (c->quar_sticky) {
                    if (own) {
                        own->gpu_quar_pins++;
                    }

                    gpu_quarantine_proc(own);
                } else {
                    u8 q_mec = 0, q_gfx = 0;
                    u64 q_mec_seq = 0, q_gfx_seq = 0;
                    int q_ok = 1;

                    if (mec_busy) {
                        q_mec_seq =
                            (s_mec_ready && !s_mec_failed) ? mec0_emit_barrier_fence() : 0ull;
                        if (q_mec_seq) {
                            q_mec = 1;

                            if (q_mec_seq > c->quar_mec_seq) {
                                c->quar_mec_seq = q_mec_seq;
                            }
                        } else {
                            q_ok = 0;
                        }
                    }

                    if (gfx_busy) {
                        q_gfx_seq =
                            (s_gfx_ready && !s_gfx_failed) ? gfx0_emit_barrier_fence() : 0ull;
                        if (q_gfx_seq) {
                            q_gfx = 1;

                            if (q_gfx_seq > c->quar_gfx_seq) {
                                c->quar_gfx_seq = q_gfx_seq;
                            }
                        } else {
                            q_ok = 0;
                        }
                    }

                    if (q_ok && (q_mec || q_gfx)) {
                        gpu_quarantine_pin(own, pin_id, q_mec, q_mec_seq, q_gfx, q_gfx_seq);
                    } else {
                        c->quar_sticky = 1;

                        if (own) {
                            own->gpu_quar_pins++;
                        }

                        gpu_quarantine_proc(own);
                    }
                }

                if (c->pin_count) {
                    c->pin_count--;
                }

                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            u8 need_mec = 0, need_gfx = 0;
            u64 mec_seq = 0, gfx_seq = 0;
            int mec_ok = 1, gfx_ok = 1;

            if (mec_busy) {
                mec_seq = (s_mec_ready && !s_mec_failed) ? mec0_emit_barrier_fence() : 0ull;
                if (mec_seq) {
                    need_mec = 1;
                } else {
                    mec_ok = 0;
                }
            }

            if (gfx_busy) {
                gfx_seq = (s_gfx_ready && !s_gfx_failed) ? gfx0_emit_barrier_fence() : 0ull;
                if (gfx_seq) {
                    need_gfx = 1;
                } else {
                    gfx_ok = 0;
                }
            }

            if (need_mec || need_gfx) {
                kmutex_unlock(&s_gpu_mtx);

                if (need_mec && !mec0_wait_fence_ex(mec_seq, 5000, 1, 0)) {
                    mec_ok = 0;
                }

                if (need_gfx && !gfx0_wait_fence_ex(gfx_seq, 5000, 1, 0)) {
                    gfx_ok = 0;
                }

                kmutex_lock(&s_gpu_mtx);
            }

            GpuCtx *c2 = ctx_lookup(h);
            int same_ctx = (c2 == c && c2->gen == cgen);

            if (!mec_ok || !gfx_ok) {
                int emitted_ok = (!mec_busy || need_mec) && (!gfx_busy || need_gfx);

                if (same_ctx) {
                    if (!emitted_ok) {
                        c2->quar_sticky = 1;
                    } else {
                        if (!mec_ok && mec_seq > c2->quar_mec_seq) {
                            c2->quar_mec_seq = mec_seq;
                        }

                        if (!gfx_ok && gfx_seq > c2->quar_gfx_seq) {
                            c2->quar_gfx_seq = gfx_seq;
                        }
                    }

                    if (c2->pin_count) {
                        c2->pin_count--;
                    }
                }

                if (emitted_ok) {
                    gpu_quarantine_pin(own, pin_id, !mec_ok ? 1 : 0, mec_seq, !gfx_ok ? 1 : 0,
                                       gfx_seq);
                } else {
                    if (own) {
                        own->gpu_quar_pins++;
                    }

                    gpu_quarantine_proc(own);
                }

                kprintf("amdgpu: VmUnmap NC host GL2 barrier timed out (vmid=%u mec=%d gfx=%d); "
                        "quarantining pin\n",
                        vmid, mec_ok, gfx_ok);
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            if (is_user && pin_id) {
                vm_unpin(pin_id);

                if (same_ctx && c2->pin_count) {
                    c2->pin_count--;
                }
            }

            kmutex_unlock(&s_gpu_mtx);
            return 1;
        }

        if (is_user && pin_id) {
            vm_unpin(pin_id);

            if (c->pin_count) {
                c->pin_count--;
            }
        }

        kmutex_unlock(&s_gpu_mtx);
        return 1;
    }
    kmutex_unlock(&s_gpu_mtx);
    return 0;
}

u64 PetraGpuSubmitCs(u64 *a)
{
    u64 h = a[0];
    u32 ring = (u32)a[1];
    u64 ibs_u = a[2];
    u32 count = (u32)a[3];
    u64 fence_out = a[4];

    if (!count || count > GPU_CS_MAX_IBS) {
        return 0;
    }

    if (ring != PETRAGPU_RING_GFX && ring != PETRAGPU_RING_MEC) {
        return 0;
    }

    if (!w32_uok(ibs_u, (u64)count * sizeof(PetraGpuCsIbAbi), 0)) {
        return 0;
    }

    if (fence_out && !w32_uok(fence_out, 8, 1)) {
        return 0;
    }

    /* Copy IB descriptors BEFORE taking s_gpu_mtx (never fault while holding KMutex). */
    PetraGpuCsIbAbi kibs[GPU_CS_MAX_IBS];
    memcpy(kibs, (const void *)ibs_u, (usize)count * sizeof(PetraGpuCsIbAbi));

    for (u32 i = 0; i < count; i++) {
        if (!kibs[i].dw_count || kibs[i].dw_count > PACKET3_INDIRECT_BUFFER__IB_SIZE ||
            (kibs[i].ib_va & 3ull)) {
            return 0;
        }

        if (kibs[i].flags & ~(u32)PETRAGPU_IB_CE) {
            return 0;
        }

        u64 ib_bytes = (u64)kibs[i].dw_count * 4ull;
        if (kibs[i].ib_va + ib_bytes < kibs[i].ib_va ||
            kibs[i].ib_va + ib_bytes > GPU_VM_USER_LIMIT) {
            return 0;
        }
    }

    kmutex_lock(&s_gpu_mtx);

    if (s_gpu_quiesced) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    GpuCtx *c = ctx_lookup(h);
    if (!c || c->vmid < 1u || c->vmid >= 8u) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    /* H1: if lazy GFX0 init is needed while MEC0 has queued compute work, drain MEC0
       without holding s_gpu_mtx so KIQ MAP_QUEUES does not stall behind long compute
       batches or hold s_gpu_mtx across a multi-second wait. */
    if (ring == PETRAGPU_RING_GFX && c->live && !s_gfx_ready) {
        u32 cgen = c->gen;

        if (s_mec_ready && !s_mec_failed && s_mec_fence_seq &&
            !mec0_wait_fence_ex(s_mec_fence_seq, 0u, 1, 0)) {
            u64 drain_seq = s_mec_fence_seq;
            kmutex_unlock(&s_gpu_mtx);
            (void)mec0_wait_fence_ex(drain_seq, 5000, 1, 0);
            kmutex_lock(&s_gpu_mtx);

            if (s_gpu_quiesced) {
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            c = ctx_lookup(h);
            if (!c || c->gen != cgen || c->vmid < 1u || c->vmid >= 8u) {
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }
        }

        if (!s_gfx_ready && !amdgpu_gfx0_init()) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }
    }

    const u64 req_pte = GPU_PTE_VALID | GPU_PTE_EXE;
    for (u32 i = 0; i < count; i++) {
        u64 ib_bytes = (u64)kibs[i].dw_count * 4ull;
        u64 p0 = kibs[i].ib_va & ~(GPU_PAGE_SIZE - 1ull);
        u64 p1 = (kibs[i].ib_va + ib_bytes - 1ull) & ~(GPU_PAGE_SIZE - 1ull);
        for (u64 p = p0; p <= p1; p += GPU_PAGE_SIZE) {
            if ((gpuvm_lookup(&c->vm, p) & req_pte) != req_pte) {
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }
        }
    }

    u64 seq = 0;
    int ok = 0;

    if (c->live) {
        if (s_vmid_pdb2_pa[c->vmid] != c->vm.pdb2_pa) {
            if (!amdgpu_vmid_set_pd(c->vmid, c->vm.pdb2_pa)) {
                gpu_mark_all_rings_failed("SubmitCs VMID TLB flush timeout");
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }
        }

        if (ring == PETRAGPU_RING_GFX) {
            if (!s_gfx_ready) {
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            c->used_gfx = 1;
        } else {
            c->used_mec = 1;
        }

        ok = (ring == PETRAGPU_RING_GFX) ? gfx0_submit_ibs(c->vmid, kibs, count, &seq)
                                         : mec0_submit_ibs(c->vmid, kibs, count, &seq);
    } else {
#if AMDGPU_DIAG
        seq = ++c->fence_seq;
        ok = 1;
#endif
    }

    if (ok && ring == PETRAGPU_RING_GFX) {
        c->last_gfx_fence = FENCE_GFX_FLAG | seq;

        if (c->live && seq > c->last_gfx_seq) {
            c->last_gfx_seq = seq;
        }
    } else if (ok && ring != PETRAGPU_RING_GFX) {
        if (c->live && seq > c->last_mec_seq) {
            c->last_mec_seq = seq;
        }
    }

    kmutex_unlock(&s_gpu_mtx);

    if (!ok) {
        return 0;
    }

    if (fence_out) {
        if (!w32_uok(fence_out, 8, 1)) {
            return 0;
        }

        u64 flag = (ring == PETRAGPU_RING_GFX) ? FENCE_GFX_FLAG : FENCE_MEC_FLAG;
        *(u64 *)fence_out = flag | seq;
    }

    return 1;
}

u64 PetraGpuQueryFault(u64 *a)
{
    u64 h = a[0], out_u = a[1];
    int clear = a[2] != 0;

    if (!w32_uok(out_u, sizeof(PetraGpuVmFaultAbi), 1)) {
        return 0;
    }

    PetraGpuVmFaultAbi flt;
    memset(&flt, 0, sizeof flt);
    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    amdgpu_query_vm_fault_vmid(c->vmid, &flt, clear);
    kmutex_unlock(&s_gpu_mtx);

    if (!w32_uok(out_u, sizeof(PetraGpuVmFaultAbi), 1)) {
        return 0;
    }

    memcpy((void *)out_u, &flt, sizeof flt);
    return 1;
}

u64 PetraGpuPinHost(u64 *a)
{
    u64 h = a[0], uva = a[1], size = a[2], out_va = a[3];

    if (!size || size > ~0ull - (PAGE_SIZE - 1ull) || (uva & 0xFFF) || !w32_uok(out_va, 8, 1)) {
        return 0;
    }

    u64 npages = (size + PAGE_SIZE - 1) / PAGE_SIZE;

    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int pslot = -1;
    for (int i = 0; i < MAX_CTX_PINS; i++) {
        if (!c->pins[i].used) {
            pslot = i;
            break;
        }
    }

    if (pslot < 0) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuPinHost: pin table full (MAX_CTX_PINS=%d)%s\n", MAX_CTX_PINS,
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    if (gpu_proc_pin_count(g_proc) >= GPU_MAX_PROC_PINS) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuPinHost denied for pid %u: per-process GPU pin limit reached "
                    "(%u)%s\n",
                    g_proc ? g_proc->pid : 0u, GPU_MAX_PROC_PINS, s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    if (c->vmid >= 1u &&
        (npages * PAGE_SIZE > GPU_MAX_PROC_GART_BYTES ||
         gpu_proc_gart_bytes(g_proc) + npages * PAGE_SIZE > GPU_MAX_PROC_GART_BYTES)) {
        static int s_l;
        static u64 s_t;
        static u32 s_s;

        if (gpu_log_allow(&s_l, &s_t, &s_s)) {
            kprintf("amdgpu: PetraGpuPinHost denied for pid %u: per-process GART cap (%llu MB) "
                    "exceeded%s\n",
                    g_proc ? g_proc->pid : 0u, GPU_MAX_PROC_GART_BYTES >> 20,
                    s_s ? " (rate-limited)" : "");
            s_s = 0;
        }

        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int pin_id = vm_pin(uva, npages, 1);
    if (!pin_id) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    u64 gva = 0, goff = 0;

    if (c->live) {
        if (!s_live_gart ||
            !vram_alloc(s_live_gart, npages * GPU_PAGE_SIZE, GPU_PAGE_SIZE, &goff)) {
            vm_unpin(pin_id);
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        int gmap = amdgpu_gart_map_user(goff, g_proc->as, uva, npages);
        if (gmap <= 0) {
            if (gmap < 0) {
                /* TLB flush timed out: fail closed, keep GART span and host pages pinned. */
                gpu_mark_all_rings_failed("PinHost GART TLB flush timeout");

                if (g_proc) {
                    g_proc->gpu_quar_pins++;
                }

                gpu_quarantine_proc(g_proc);
            } else {
                vram_free(s_live_gart, goff, npages * GPU_PAGE_SIZE);
                vm_unpin(pin_id);
            }

            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        /* VMID 1..7 gets a tagged SDMA-only DMA handle outside 48-bit GPUVM space so
           it can never collide with PetraGpuVmMap* addresses or be accessed by shaders. */
        gva = (c->vmid == 0u) ? (s_gart_start + goff) : (GPU_VM_PIN_TAG + goff);
    } else {
#if AMDGPU_DIAG
        if (c->vmid == 0u) {
            gva = c->host_next;

            u64 flags = GPU_PTE_READ | GPU_PTE_WRITE | GPU_PTE_MTYPE_NV10(GPU_MTYPE_CC);
            if (!gpuvm_map_user(&c->vm, gva, g_proc->as, uva, npages, flags)) {
                vm_unpin(pin_id);
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }
        } else {
            gva = GPU_VM_PIN_TAG + (c->host_next - CTX_HOST_BASE);
        }

        c->host_next += (npages + 1) * PAGE_SIZE;
#else
        vm_unpin(pin_id);
        kmutex_unlock(&s_gpu_mtx);
        return 0;
#endif
    }

    c->pins[pslot].used = 1;
    c->pins[pslot].draining = 0;
    c->pins[pslot].pin_id = pin_id;
    c->pins[pslot].gpu_va = gva;
    c->pins[pslot].gart_off = goff;
    c->pins[pslot].user_va = uva;
    c->pins[pslot].npages = npages;
    c->pin_count++;
    kmutex_unlock(&s_gpu_mtx);

    if (!w32_uok(out_va, 8, 1)) {
        return 0;
    }

    *(u64 *)out_va = gva;
    return 1;
}

u64 PetraGpuUnpinHost(u64 *a)
{
    u64 h = a[0], gva = a[1];
    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int pslot = -1;
    for (int i = 0; i < MAX_CTX_PINS; i++) {
        if (c->pins[i].used && c->pins[i].gpu_va == gva) {
            pslot = i;
            break;
        }
    }

    if (pslot < 0 || c->pins[pslot].draining) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    /* Mark draining before unlocking so concurrent PetraGpuSubmitCopy cannot start
       new SDMA0 transfers against this pin, and capture the fixed last_sdma_seq once
       so continuous copies on other pins cannot extend our wait into a false timeout. */
    c->pins[pslot].draining = 1;
    int target_pin_id = c->pins[pslot].pin_id;
    u32 cgen = c->gen;
    Process *own = c->owner;
    u32 wait_seq = (c->live && c->used_sdma) ? c->last_sdma_seq : 0u;
    u64 deadline = time_us() + 5000000ull;

    while (c->live && wait_seq && !sdma0_wait_host_fence_ex(wait_seq, 0u, 1, 0)) {
        u64 now = time_us();
        if (now >= deadline) {
            gpu_quarantine_proc(own);
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        u32 rem_ms = (u32)((deadline - now + 999ull) / 1000ull);
        if (rem_ms > 5000u) {
            rem_ms = 5000u;
        }

        kmutex_unlock(&s_gpu_mtx);
        int ok = sdma0_wait_host_fence_ex(wait_seq, rem_ms, 1, 0);
        kmutex_lock(&s_gpu_mtx);

        if (!ok) {
            gpu_quarantine_proc(own);
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        c = ctx_lookup(h);
        if (!c || c->gen != cgen) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        pslot = -1;
        for (int i = 0; i < MAX_CTX_PINS; i++) {
            if (c->pins[i].used && c->pins[i].pin_id == target_pin_id) {
                pslot = i;
                break;
            }
        }

        if (pslot < 0) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }
    }

    if (c->live) {
        if (!amdgpu_gart_unmap(c->pins[pslot].gart_off, c->pins[pslot].npages)) {
            gpu_mark_all_rings_failed("UnpinHost GART TLB flush timeout");
            gpu_quarantine_proc(own);
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        if (s_live_gart) {
            vram_free(s_live_gart, c->pins[pslot].gart_off, c->pins[pslot].npages * GPU_PAGE_SIZE);
        }
    }

#if AMDGPU_DIAG
    else if (c->vmid == 0u) {
        gpuvm_unmap(&c->vm, gva, c->pins[pslot].npages);
    }
#endif
    vm_unpin(c->pins[pslot].pin_id);

    if (c->pin_count) {
        c->pin_count--;
    }

    c->pins[pslot].used = 0;
    c->pins[pslot].draining = 0;
    kmutex_unlock(&s_gpu_mtx);
    return 1;
}

/* Resolve a copy endpoint [va, va + bytes) for SDMA0.
   - VMID 0: validated against owned VRAM/GART ranges; returns raw MC address.
   - VMID 1..7: resolves either a tagged SDMA host pin (c->pins[]) to GART MC or
     a mapped VRAM range (c->vmmaps[], enforcing PETRAGPU_VM_WRITE when writing)
     to physical VRAM MC. */
static int ctx_resolve_sdma_mc(const GpuCtx *c, u64 va, u64 bytes, int need_write, u64 *mc_out)
{
    if (!bytes || va + bytes < va) {
        return 0;
    }

    if (c->vmid == 0u) {
        if (c->live) {
            if (!ctx_range_valid(c, va, bytes)) {
                return 0;
            }

            if (mc_out) {
                *mc_out = va;
            }

            return 1;
        }

#if AMDGPU_DIAG
        if ((gpuvm_lookup(&c->vm, va) & GPU_PTE_VALID) &&
            (gpuvm_lookup(&c->vm, va + bytes - 1ull) & GPU_PTE_VALID)) {
            if (mc_out) {
                *mc_out = va;
            }

            return 1;
        }
#endif
        return 0;
    }

    if (va >= GPU_VM_PIN_TAG) {
        for (int i = 0; i < MAX_CTX_PINS; i++) {
            if (c->pins[i].used && !c->pins[i].draining && va >= c->pins[i].gpu_va &&
                va + bytes <= c->pins[i].gpu_va + c->pins[i].npages * PAGE_SIZE) {
                if (mc_out) {
                    *mc_out = c->live
                                  ? (s_gart_start + c->pins[i].gart_off + (va - c->pins[i].gpu_va))
                                  : va;
                }

                return 1;
            }
        }
        return 0;
    }

    if (c->vmmaps) {
        for (int i = 0; i < MAX_CTX_VMMAPS; i++) {
            if (c->vmmaps[i].used && !c->vmmaps[i].is_user && va >= c->vmmaps[i].gpu_va &&
                va + bytes <= c->vmmaps[i].gpu_va + c->vmmaps[i].npages * GPU_PAGE_SIZE) {
                if (need_write && !(c->vmmaps[i].vm_flags & PETRAGPU_VM_WRITE)) {
                    return 0;
                }

                if (mc_out) {
                    *mc_out = c->live
                                  ? (s_fb_start + c->vmmaps[i].vram_pa + (va - c->vmmaps[i].gpu_va))
                                  : va;
                }

                return 1;
            }
        }
    }

    return 0;
}

u64 PetraGpuSubmitCopy(u64 *a)
{
    u64 h = a[0], dst_va = a[1], src_va = a[2], bytes = a[3], fence_out = a[4];

    if (!bytes || bytes > (1u << 30) || src_va + bytes < src_va || dst_va + bytes < dst_va) {
        return 0;
    }

    if (fence_out && !w32_uok(fence_out, 8, 1)) {
        return 0;
    }

    /* Chunk live copies in 16 MB batches, releasing s_gpu_mtx while waiting between
       batches so large uploads do not stall the desktop compositor. */
    u64 seq = 0, off = 0;
    while (off < bytes) {
        u64 n = bytes - off;
        if (n > (16ull << 20)) {
            n = 16ull << 20;
        }

        kmutex_lock(&s_gpu_mtx);

        GpuCtx *c = s_gpu_quiesced ? NULL : ctx_lookup(h);
        if (!c) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        if (c->live) {
            u64 src_mc = 0, dst_mc = 0;
            if (!s_sdma_ready || s_sdma_failed ||
                !ctx_resolve_sdma_mc(c, src_va + off, n, 0, &src_mc) ||
                !ctx_resolve_sdma_mc(c, dst_va + off, n, 1, &dst_mc)) {
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            _mm_sfence();
            c->used_sdma = 1;

            seq = (u64)sdma0_submit_copy_host_fence(dst_mc, src_mc, n);
            if (seq) {
                c->last_sdma_seq = (u32)seq;
            }

            kmutex_unlock(&s_gpu_mtx);

            if (!seq) {
                return 0;
            }

            off += n;

            if (off < bytes && !sdma0_wait_host_fence_ex((u32)seq, 5000, 0, 0)) {
                return 0;
            }
        } else {
#if AMDGPU_DIAG
            int sim_ok = ctx_resolve_sdma_mc(c, src_va, bytes, 0, NULL) &&
                         ctx_resolve_sdma_mc(c, dst_va, bytes, 1, NULL);
            if (sim_ok) {
                seq = ++c->fence_seq;
                sdma52_emit_copy_linear(&c->sdma, src_va, dst_va, (u32)bytes);
                sdma52_emit_fence(&c->sdma, c->sdma.phys, (u32)seq);
            }

            kmutex_unlock(&s_gpu_mtx);

            if (!sim_ok) {
                return 0;
            }

            break;
#else
            kmutex_unlock(&s_gpu_mtx);
            return 0;
#endif
        }
    }

    if (fence_out) {
        if (!w32_uok(fence_out, 8, 1)) {
            return 0;
        }

        *(u64 *)fence_out = seq;
    }

    return 1;
}

/* Check a kernel copy of a ring-3 dispatch descriptor and clear the GFX10.3
   PRIV/DEBUG_MODE bits of COMPUTE_PGM_RSRC1. 1 = may be emitted. */
static int dispatch_desc_check(const GpuCtx *c, PetraGpuDispatchAbi *d)
{
    if (!d->shader_va || (d->shader_va & 0xFFu) || (d->num_user_sgprs & 0xFFu) > 16u) {
        return 0;
    }

    d->rsrc1 &= ~(AMD_COMPUTE_PGM_RSRC1_PRIV | AMD_COMPUTE_PGM_RSRC1_DEBUG_MODE);

    if (c->vmid >= 1u) {
        if (d->shader_va >= GPU_VM_USER_LIMIT || d->shader_va + 256ull > GPU_VM_USER_LIMIT) {
            return 0;
        }

        return (gpuvm_lookup(&c->vm, d->shader_va) & (GPU_PTE_VALID | GPU_PTE_EXE)) ==
               (GPU_PTE_VALID | GPU_PTE_EXE);
    }

    if (c->live) {
        return ctx_range_valid(c, d->shader_va, 256);
    }

#if AMDGPU_DIAG
    return (gpuvm_lookup(&c->vm, d->shader_va) & GPU_PTE_VALID) != 0;
#else
    return 0;
#endif
}

/* Lazily allocate and map the 4 kernel-owned read-only/executable scratch IBs into
   a live VMID 1..7 context's GPUVM, then acquire an idle round-robin slot (looping
   under s_gpu_mtx after any unlocked fence wait so concurrent threads cannot race
   onto an active IB slot). Caller holds s_gpu_mtx. */
static int ctx_vm_acquire_kib(u64 h, GpuCtx **c_inout, u32 *slot_out, int *unlocked_out)
{
    if (unlocked_out) {
        *unlocked_out = 0;
    }

    GpuCtx *c = *c_inout;

    if (!s_mec_ready || s_mec_failed) {
        return 0;
    }

    if (!c->kib_cpu[0]) {
        u64 pte = GPU_PTE_EXE | GPU_PTE_READ | GPU_PTE_MTYPE_NV10(GPU_MTYPE_UC);
        for (int i = 0; i < GPU_CTX_SCRATCH_IBS; i++) {
            u64 pa = 0;
            u32 *cpu = (u32 *)dma_alloc(GPU_CTX_SCRATCH_IB_PAGES, 1, DMA_HIGH | DMA_ZERO, &pa);

            u64 gva = GPU_VM_KIB_BASE + (u64)i * GPU_CTX_SCRATCH_IB_SZ;
            if (!cpu || !gpuvm_map_host(&c->vm, gva, pa, GPU_CTX_SCRATCH_IB_PAGES, pte)) {
                if (cpu) {
                    dma_free(cpu, GPU_CTX_SCRATCH_IB_PAGES);
                }

                for (int j = 0; j < i; j++) {
                    gpuvm_unmap(&c->vm, GPU_VM_KIB_BASE + (u64)j * GPU_CTX_SCRATCH_IB_SZ,
                                GPU_CTX_SCRATCH_IB_PAGES);
                    dma_free(c->kib_cpu[j], GPU_CTX_SCRATCH_IB_PAGES);
                    c->kib_cpu[j] = NULL;
                    c->kib_pa[j] = 0;
                }
                return 0;
            }

            c->kib_cpu[i] = cpu;
            c->kib_pa[i] = pa;
            c->kib_fence[i] = 0;
        }
        s_vmid_dirty[c->vmid] = 1;
    }

    u32 cgen = c->gen;
    u64 deadline = time_us() + 5000000ull;
    for (;;) {
        if (!s_mec_ready || s_mec_failed) {
            return 0;
        }

        u32 slot = c->kib_next & (GPU_CTX_SCRATCH_IBS - 1u);
        if (!c->kib_fence[slot] || mec0_wait_fence_ex(c->kib_fence[slot], 0u, 1, 0)) {
            *c_inout = c;
            *slot_out = slot;
            return 1;
        }

        u64 now = time_us();
        if (now >= deadline) {
            return 0;
        }

        u32 rem_ms = (u32)((deadline - now + 999ull) / 1000ull);
        if (rem_ms > 5000u) {
            rem_ms = 5000u;
        }

        u64 wait_seq = c->kib_fence[slot];

        if (unlocked_out) {
            *unlocked_out = 1;
        }

        kmutex_unlock(&s_gpu_mtx);
        int ok = mec0_wait_fence_ex(wait_seq, rem_ms, 1, 0);
        kmutex_lock(&s_gpu_mtx);

        if (!ok) {
            return 0;
        }

        c = ctx_lookup(h);
        if (!c || c->gen != cgen || !c->live || c->vmid < 1u || !c->kib_cpu[0]) {
            return 0;
        }
    }
}

static int ctx_vm_submit_kib_dw(GpuCtx *c, u32 slot, u32 dw_count, u64 *seq_out)
{
    if (!dw_count || dw_count > (u32)(GPU_CTX_SCRATCH_IB_SZ / 4ull)) {
        return 0;
    }

    _mm_sfence();

    if (s_vmid_pdb2_pa[c->vmid] != c->vm.pdb2_pa) {
        if (!amdgpu_vmid_set_pd(c->vmid, c->vm.pdb2_pa)) {
            gpu_mark_all_rings_failed("SubmitBatch VMID TLB flush timeout");
            return 0;
        }
    }

    PetraGpuCsIbAbi cs_ib;
    cs_ib.ib_va = GPU_VM_KIB_BASE + (u64)slot * GPU_CTX_SCRATCH_IB_SZ;
    cs_ib.dw_count = dw_count;
    cs_ib.flags = 0u;
    c->used_mec = 1;

    u64 seq = 0;
    if (!mec0_submit_ibs(c->vmid, &cs_ib, 1u, &seq)) {
        return 0;
    }

    c->kib_fence[slot] = seq;
    c->kib_next++;

    if (seq > c->last_mec_seq) {
        c->last_mec_seq = seq;
    }

    if (seq_out) {
        *seq_out = seq;
    }

    return 1;
}

static PetraGpuDispatchAbi *batch_buf_get(void)
{
    PetraGpuDispatchAbi *b = s_batch_buf;
    s_batch_buf = NULL;

    if (!b) {
        b = (PetraGpuDispatchAbi *)pages_alloc(GPU_BATCH_BUF_PAGES, 0);
        if (!b) {
            static int s_l;
            static u64 s_t;
            static u32 s_s;

            if (gpu_log_allow(&s_l, &s_t, &s_s)) {
                kprintf(
                    "amdgpu: PetraGpuSubmitBatch: no memory for the %llu-page descriptor copy%s\n",
                    (u64)GPU_BATCH_BUF_PAGES, s_s ? " (rate-limited)" : "");
                s_s = 0;
            }
        }
    }

    return b;
}

static void batch_buf_put(PetraGpuDispatchAbi *b)
{
    if (!s_batch_buf && gpu_active_ctx_count() > 0) {
        s_batch_buf = b;
    } else {
        pages_free(b, GPU_BATCH_BUF_PAGES);
    }
}

u64 PetraGpuSubmitDispatch(u64 *a)
{
    u64 h = a[0], desc_u = a[1], fence_out = a[2];

    if (!w32_uok(desc_u, sizeof(PetraGpuDispatchAbi), 0)) {
        return 0;
    }

    if (fence_out && !w32_uok(fence_out, 8, 1)) {
        return 0;
    }

    PetraGpuDispatchAbi d;
    memcpy(&d, (const void *)desc_u, sizeof d);

    u64 seq = 0;
    int ok = 0;
    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = s_gpu_quiesced ? NULL : ctx_lookup(h);
    if (c && c->vmid == 0u && dispatch_desc_check(c, &d)) {
        if (c->live) {
            c->used_mec = 1;
            ok = mec0_submit_dispatch_ex(&d, fence_out != 0, &seq, 0);
            mec0_flush();
        } else {
#if AMDGPU_DIAG
            seq = ++c->fence_seq;
            ok = 1;
#endif
        }
    } else if (c && c->vmid >= 1u && dispatch_desc_check(c, &d)) {
        if (c->live) {
            u32 slot = 0;

            int unlocked = 0;
            if (ctx_vm_acquire_kib(h, &c, &slot, &unlocked) &&
                (!unlocked || dispatch_desc_check(c, &d))) {
                u32 dw =
                    mec0_compile_ib(&d, 1u, c->kib_cpu[slot], (u32)(GPU_CTX_SCRATCH_IB_SZ / 4ull));
                ok = ctx_vm_submit_kib_dw(c, slot, dw, &seq);
            }
        } else {
#if AMDGPU_DIAG
            seq = ++c->fence_seq;
            ok = 1;
#endif
        }
    }

    kmutex_unlock(&s_gpu_mtx);

    if (!ok) {
        return 0;
    }

    if (fence_out) {
        if (!w32_uok(fence_out, 8, 1)) {
            return 0;
        }

        *(u64 *)fence_out = FENCE_MEC_FLAG | seq;
    }

    return 1;
}

u64 PetraGpuSubmitBatch(u64 *a)
{
    u64 h = a[0], descs_u = a[1];
    u32 count = (u32)a[2];
    u64 fence_out = a[3];

    if (!count || count > GPU_BATCH_MAX) {
        return 0;
    }

    if (!w32_uok(descs_u, (u64)count * sizeof(PetraGpuDispatchAbi), 0)) {
        return 0;
    }

    if (fence_out && !w32_uok(fence_out, 8, 1)) {
        return 0;
    }

    PetraGpuDispatchAbi *d = batch_buf_get();
    if (!d) {
        return 0;
    }

    /* The only read of the ring-3 descriptors; validation and emission use the copy. */
    memcpy(d, (const void *)descs_u, (usize)count * sizeof(PetraGpuDispatchAbi));

    u64 seq = 0;
    int ok = 0;
    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = s_gpu_quiesced ? NULL : ctx_lookup(h);
    if (c && c->vmid == 0u) {
        ok = 1;
        for (u32 i = 0; ok && i < count; i++) {
            ok = dispatch_desc_check(c, &d[i]);
        }

        if (ok && c->live) {
            c->used_mec = 1;
            u64 batch_start_wptr = s_mec_committed;
            for (u32 i = 0; ok && i < count; i++) {
                ok = mec0_submit_dispatch_ex(&d[i], (i + 1u == count) && fence_out != 0, &seq, 0);
                if (ok && s_mec_committed == batch_start_wptr &&
                    s_mec_wptr - s_mec_committed >= 512u) {
                    mec0_commit();
                }
            }
            mec0_flush();
        } else if (ok) {
#if AMDGPU_DIAG
            seq = ++c->fence_seq;
#else
            ok = 0;
#endif
        }
    } else if (c && c->vmid >= 1u) {
        ok = 1;
        for (u32 i = 0; ok && i < count; i++) {
            ok = dispatch_desc_check(c, &d[i]);
        }

        if (ok && c->live) {
            u32 slot = 0;
            int unlocked = 0;

            ok = ctx_vm_acquire_kib(h, &c, &slot, &unlocked);
            if (ok && unlocked) {
                for (u32 i = 0; ok && i < count; i++) {
                    ok = dispatch_desc_check(c, &d[i]);
                }
            }

            if (ok) {
                u32 dw = mec0_compile_ib(d, count, c->kib_cpu[slot],
                                         (u32)(GPU_CTX_SCRATCH_IB_SZ / 4ull));
                ok = ctx_vm_submit_kib_dw(c, slot, dw, &seq);
            }
        } else if (ok) {
#if AMDGPU_DIAG
            seq = ++c->fence_seq;
#else
            ok = 0;
#endif
        }
    }

    kmutex_unlock(&s_gpu_mtx);
    batch_buf_put(d);

    if (!ok) {
        return 0;
    }

    if (fence_out) {
        if (!w32_uok(fence_out, 8, 1)) {
            return 0;
        }

        *(u64 *)fence_out = FENCE_MEC_FLAG | seq;
    }

    return 1;
}

static u64 wait_fence_common(u64 h, u64 fence, u32 timeout_ms, int mark_fail)
{
    GpuCtx *c = ctx_lookup(h);
    if (!c || !fence) {
        return 0;
    }

    int live = c->live;
    if (live) {
        int ok = 0;
        int ring_fail = (mark_fail && timeout_ms >= 30000u) ? 1 : 0;

        /* A value that was never issued would time out and mark the ring failed. */
        if (fence & FENCE_MEC_FLAG) {
            u64 seq = fence & ~(FENCE_MEC_FLAG | FENCE_GFX_FLAG);
            if (seq > s_mec_fence_seq) {
                return 0;
            }

            ok = mec0_wait_fence_ex(seq, timeout_ms, 0, ring_fail);
        } else if (fence & FENCE_GFX_FLAG) {
            u64 seq = fence & ~(FENCE_MEC_FLAG | FENCE_GFX_FLAG);
            if (seq > s_gfx_fence_seq) {
                return 0;
            }

            ok = gfx0_wait_fence_ex(seq, timeout_ms, 0, ring_fail);
        } else {
            if ((i32)((u32)fence - s_sdma_fence_seq) > 0) {
                return 0;
            }

            ok = sdma0_wait_host_fence_ex((u32)fence, timeout_ms, 0, ring_fail);
        }

        /* Invalidate HDP read cache after GPU completion so CPU BAR0 readbacks are coherent. */
        if (ok) {
            amdgpu_hdp_invalidate();
        }

        return ok ? 1 : 0;
    }

#if AMDGPU_DIAG
    u64 raw = fence & ~(FENCE_MEC_FLAG | FENCE_GFX_FLAG);
    if (raw > c->fence_seq) {
        return 0;
    }

    return 1;
#else
    return 0;
#endif
}

u64 PetraGpuWaitFence(u64 *a) { return wait_fence_common(a[0], a[1], 10000u, 1); }

u64 PetraGpuWaitFenceEx(u64 *a)
{
    u32 timeout_ms = (a[2] > 60000ull) ? 60000u : (u32)a[2];
    /* Non-fatal user timeout (e.g. Vulkan vkWaitForFences with short/zero timeout):
       only mark a ring failed if a >= 30 s blocking wait expires. */
    int mark_fail = (timeout_ms >= 30000u) ? 1 : 0;
    return wait_fence_common(a[0], a[1], timeout_ms, mark_fail);
}

u64 PetraGpuMapFence(u64 *a)
{
    u64 h = a[0], out_va = a[1];

    if (!w32_uok(out_va, 8, 1)) {
        return 0;
    }

    u64 uva = 0;
    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (c && c->live && s_gart_ready && s_host_fence_pa) {
        if (c->fence_uva) {
            uva = c->fence_uva;
        } else if (!IS_WOW64 || (h - 1ull) * PAGE_SIZE < 0x100000ull) {
            u64 cand = GPU_FENCE_AREA + (h - 1ull) * PAGE_SIZE;
            if (vm_map_phys(cand, s_host_fence_pa, 1, PTE_NX | VM_CACHE_WB)) {
                c->fence_uva = cand;
                uva = cand;
            }
        }
    }

    kmutex_unlock(&s_gpu_mtx);

    if (!uva || !w32_uok(out_va, 8, 1)) {
        return 0;
    }

    *(u64 *)out_va = IS_WOW64 ? (u64)(u32)uva : uva;
    return 1;
}

/* Inline MEC0 PACKET3_WRITE_DATA (DST_SEL=TC_L2, WR_CONFIRM=1, ADDR_INCR=0):
   copies <= 64 KB of 4-byte-aligned ring-3 data directly into dst_gva on the compute
   ring, avoiding an SDMA round trip, GL2 invalidate, and intermediate fence wait. */
u64 PetraGpuWriteVram(u64 *a)
{
    u64 h = a[0], dst_gva = a[1], src_uva = a[2], bytes = a[3], fence_out = a[4];

    if (!bytes || bytes > PETRAGPU_WRITE_VRAM_MAX || (bytes & 3u) || (dst_gva & 3u)) {
        return 0;
    }

    if (!w32_uok(src_uva, bytes, 0)) {
        return 0;
    }

    if (fence_out && !w32_uok(fence_out, 8, 1)) {
        return 0;
    }

    /* Copy ring-3 source once into kernel memory (RULES 3.3); reuse s_batch_buf (224 KB). */
    PetraGpuDispatchAbi *kb = batch_buf_get();
    if (!kb) {
        return 0;
    }

    memcpy(kb, (const void *)src_uva, (usize)bytes);

    int ok = 0;
    u64 seq = 0;
    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = s_gpu_quiesced ? NULL : ctx_lookup(h);
    if (c && c->vmid == 0u) {
        if (c->live) {
            if (ctx_range_valid(c, dst_gva, bytes)) {
                const u32 *src_dw = (const u32 *)kb;
                u32 total_dw = (u32)(bytes >> 2), done = 0;
                c->used_mec = 1;
                ok = 1;
                while (done < total_dw) {
                    u32 chunk = total_dw - done;
                    if (chunk > 256u) {
                        chunk = 256u;
                    }

                    if (!mec0_ensure_space_ex(chunk + 16u, 0)) {
                        ok = 0;
                        break;
                    }

                    u64 cur_dst = dst_gva + ((u64)done << 2);
                    mec0_push(PM4_TYPE3(PM4_OP_WRITE_DATA, 3u + chunk));
                    mec0_push(PM4_WRITE_DATA_DST_TC_L2 | PM4_WRITE_DATA_WR_CONFIRM);
                    mec0_push((u32)cur_dst);
                    mec0_push((u32)(cur_dst >> 32));
                    for (u32 j = 0; j < chunk; j++) {
                        mec0_push(src_dw[done + j]);
                    }
                    done += chunk;
                }

                if (ok && fence_out) {
                    if (!mec0_ensure_space_ex(16u, 0)) {
                        ok = 0;

                        if (done) {
                            mec0_flush();
                        }
                    } else {
                        seq = ++s_mec_fence_seq;
                        mec0_release_mem64(mec0_fence_mc(), seq);
                        mec0_commit();
                    }
                } else if (ok) {
                    mec0_flush();
                } else if (done) {
                    mec0_flush();
                }
            }
        } else {
#if AMDGPU_DIAG
            u64 p_start = dst_gva & ~(GPU_PAGE_SIZE - 1ull);
            u64 p_end = (dst_gva + bytes - 1ull) & ~(GPU_PAGE_SIZE - 1ull);
            ok = 1;
            for (u64 p = p_start; p <= p_end; p += GPU_PAGE_SIZE) {
                if (!(gpuvm_lookup(&c->vm, p) & GPU_PTE_VALID)) {
                    ok = 0;
                    break;
                }
            }

            if (ok && fence_out) {
                seq = ++c->fence_seq;
            }
#endif
        }
    } else if (c && c->vmid >= 1u && dst_gva + bytes >= dst_gva &&
               dst_gva + bytes <= GPU_VM_USER_LIMIT) {
        const u64 req_pte = GPU_PTE_VALID | GPU_PTE_WRITE;
        u64 p_start = dst_gva & ~(GPU_PAGE_SIZE - 1ull);
        u64 p_end = (dst_gva + bytes - 1ull) & ~(GPU_PAGE_SIZE - 1ull);
        int pages_ok = 1;
        for (u64 p = p_start; p <= p_end; p += GPU_PAGE_SIZE) {
            if ((gpuvm_lookup(&c->vm, p) & req_pte) != req_pte) {
                pages_ok = 0;
                break;
            }
        }

        if (pages_ok && c->live) {
            u32 slot = 0;

            int unlocked = 0;
            if (ctx_vm_acquire_kib(h, &c, &slot, &unlocked)) {
                if (unlocked) {
                    for (u64 p = p_start; p <= p_end; p += GPU_PAGE_SIZE) {
                        if ((gpuvm_lookup(&c->vm, p) & req_pte) != req_pte) {
                            pages_ok = 0;
                            break;
                        }
                    }
                }

                if (pages_ok) {
                    const u32 *src_dw = (const u32 *)kb;
                    u32 total_dw = (u32)(bytes >> 2), done = 0, n = 0;
                    u32 *out = c->kib_cpu[slot];
                    while (done < total_dw) {
                        u32 chunk = total_dw - done;
                        if (chunk > 256u) {
                            chunk = 256u;
                        }

                        u64 cur_dst = dst_gva + ((u64)done << 2);
                        out[n++] = PM4_TYPE3(PM4_OP_WRITE_DATA, 3u + chunk);
                        out[n++] = PM4_WRITE_DATA_DST_TC_L2 | PM4_WRITE_DATA_WR_CONFIRM;
                        out[n++] = (u32)cur_dst;
                        out[n++] = (u32)(cur_dst >> 32);
                        for (u32 j = 0; j < chunk; j++) {
                            out[n++] = src_dw[done + j];
                        }
                        done += chunk;
                    }
                    while (n & 7u) {
                        out[n++] = PM4_NOP_SINGLE_DW;
                    }
                    ok = ctx_vm_submit_kib_dw(c, slot, n, &seq);
                }
            }
        } else if (pages_ok) {
#if AMDGPU_DIAG
            ok = 1;

            if (fence_out) {
                seq = ++c->fence_seq;
            }
#endif
        }
    }

    kmutex_unlock(&s_gpu_mtx);
    batch_buf_put(kb);

    if (!ok) {
        return 0;
    }

    if (fence_out) {
        if (!w32_uok(fence_out, 8, 1)) {
            return 0;
        }

        *(u64 *)fence_out = FENCE_MEC_FLAG | seq;
    }

    return 1;
}

u64 PetraGpuCreateIB(u64 *a)
{
    u64 h = a[0], descs_u = a[1];
    u32 count = (u32)a[2];
    u64 out_ib = a[3];

    if (!count || count > GPU_BATCH_MAX) {
        return 0;
    }

    if (!w32_uok(descs_u, (u64)count * sizeof(PetraGpuDispatchAbi), 0)) {
        return 0;
    }

    if (!w32_uok(out_ib, 8, 1)) {
        return 0;
    }

    PetraGpuDispatchAbi *d = batch_buf_get();
    if (!d) {
        return 0;
    }

    memcpy(d, (const void *)descs_u, (usize)count * sizeof(PetraGpuDispatchAbi));

    u64 ib_handle = 0;
    kmutex_lock(&s_gpu_mtx);
    GpuCtx *c = ctx_lookup(h);
    int islot = -1;

    if (c) {
        for (int i = 0; i < MAX_CTX_IBS; i++) {
            if (!c->ibs[i].used) {
                islot = i;
                break;
            }
        }

        if (islot < 0) {
            static int s_l;
            static u64 s_t;
            static u32 s_s;

            if (gpu_log_allow(&s_l, &s_t, &s_s)) {
                kprintf("amdgpu: PetraGpuCreateIB: IB table full (MAX_CTX_IBS=%u)%s\n", MAX_CTX_IBS,
                        s_s ? " (rate-limited)" : "");
                s_s = 0;
            }
        }
    }

    int ok = (islot >= 0);
    for (u32 i = 0; ok && i < count; i++) {
        ok = dispatch_desc_check(c, &d[i]);
    }

    if (ok) {
        u32 dw_count = mec0_compile_ib(d, count, NULL, 0);
        u64 npages = dw_count ? (((u64)dw_count * 4ull + PAGE_SIZE - 1ull) / PAGE_SIZE) : 0ull;

        int size_ok = (dw_count && dw_count <= PACKET3_INDIRECT_BUFFER__IB_SIZE &&
                       (c->vmid == 0u || npages * GPU_PAGE_SIZE <= GPU_CTX_USER_IB_STRIDE));
        if (size_ok) {
            u64 pa = 0;

            u32 *cpu = (u32 *)dma_alloc(npages, 1, DMA_HIGH | DMA_ZERO, &pa);
            if (cpu) {
                u32 wrote = mec0_compile_ib(d, count, cpu, (u32)(npages * (PAGE_SIZE / 4ull)));
                u64 gva = 0, goff = 0;
                int mapped = 0;

                if (wrote == dw_count) {
                    _mm_sfence();

                    if (c->vmid >= 1u) {
                        gva = GPU_CTX_USER_IB_BASE + (u64)islot * GPU_CTX_USER_IB_STRIDE;

                        u64 flags = GPU_PTE_EXE | GPU_PTE_READ | GPU_PTE_MTYPE_NV10(GPU_MTYPE_UC);
                        if (gpuvm_map_host(&c->vm, gva, pa, npages, flags)) {
                            if (c->live) {
                                s_vmid_dirty[c->vmid] = 1;
                            }

                            mapped = 1;
                        }
                    } else if (c->live) {
                        if (s_live_gart &&
                            vram_alloc(s_live_gart, npages * GPU_PAGE_SIZE, GPU_PAGE_SIZE, &goff)) {
                            if (amdgpu_gart_map_dma(goff, pa, npages, 0)) {
                                gva = s_gart_start + goff;
                                mapped = 1;
                            } else {
                                gpu_mark_all_rings_failed("CreateIB GART TLB flush timeout");
                                cpu = NULL; /* retain DMA pages under stale GART TLB */
                            }
                        }
                    } else {
#if AMDGPU_DIAG
                        gva = c->host_next;

                        u64 flags = GPU_PTE_EXE | GPU_PTE_READ | GPU_PTE_MTYPE_NV10(GPU_MTYPE_UC);
                        if (gpuvm_map_host(&c->vm, gva, pa, npages, flags)) {
                            c->host_next += (npages + 1) * PAGE_SIZE;
                            mapped = 1;
                        }
#endif
                    }
                }

                if (mapped) {
                    c->ibs[islot].used = 1;
                    c->ibs[islot].draining = 0;
                    c->ibs[islot].cpu = cpu;
                    c->ibs[islot].pa = pa;
                    c->ibs[islot].npages = npages;
                    c->ibs[islot].gpu_va = gva;
                    c->ibs[islot].gart_off = goff;
                    c->ibs[islot].dw_count = dw_count;
                    c->ibs[islot].last_fence = 0;
                    ib_handle = (u64)(islot + 1);
                } else if (cpu) {
                    dma_free(cpu, npages);
                }
            }
        }
    }

    kmutex_unlock(&s_gpu_mtx);
    batch_buf_put(d);

    if (!ib_handle || !w32_uok(out_ib, 8, 1)) {
        return 0;
    }

    *(u64 *)out_ib = ib_handle;
    return 1;
}

u64 PetraGpuSubmitIB(u64 *a)
{
    u64 h = a[0], ib_h = a[1], fence_out = a[2];

    if (ib_h < 1 || ib_h > MAX_CTX_IBS) {
        return 0;
    }

    if (fence_out && !w32_uok(fence_out, 8, 1)) {
        return 0;
    }

    u64 seq = 0;
    int ok = 0;
    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = s_gpu_quiesced ? NULL : ctx_lookup(h);
    if (c && c->ibs[ib_h - 1].used && !c->ibs[ib_h - 1].draining) {
        GpuCtxIb *ib = &c->ibs[ib_h - 1];

        if (c->live) {
            if (c->vmid == 0u) {
                if (mec0_ensure_space_ex(16u, 0)) {
                    c->used_mec = 1;
                    mec0_push(PM4_TYPE3(PM4_OP_INDIRECT_BUFFER, 3u));
                    mec0_push((u32)(ib->gpu_va & ~3ull));
                    mec0_push((u32)(ib->gpu_va >> 32));
                    mec0_push(PM4_IB_VALID |
                              (ib->dw_count & PACKET3_INDIRECT_BUFFER__IB_SIZE)); /* VMID = 0 */
                    s_mec_static_init = 0;

                    if (fence_out) {
                        seq = ++s_mec_fence_seq;
                        mec0_release_mem64(mec0_fence_mc(), seq);
                        mec0_commit();
                        ib->last_fence = seq;

                        if (seq > c->last_mec_seq) {
                            c->last_mec_seq = seq;
                        }
                    } else {
                        ib->last_fence = 0; /* force barrier fence on DestroyIB */
                        mec0_flush();
                    }

                    ok = 1;
                }
            } else {
                if (s_vmid_pdb2_pa[c->vmid] != c->vm.pdb2_pa &&
                    !amdgpu_vmid_set_pd(c->vmid, c->vm.pdb2_pa)) {
                    gpu_mark_all_rings_failed("SubmitIB VMID TLB flush timeout");
                } else {
                    PetraGpuCsIbAbi cs_ib;
                    cs_ib.ib_va = ib->gpu_va;
                    cs_ib.dw_count = ib->dw_count;
                    cs_ib.flags = 0u;
                    c->used_mec = 1;

                    ok = mec0_submit_ibs(c->vmid, &cs_ib, 1u, &seq);
                    if (ok) {
                        ib->last_fence = seq;

                        if (seq > c->last_mec_seq) {
                            c->last_mec_seq = seq;
                        }
                    }
                }
            }
        } else {
#if AMDGPU_DIAG
            if (gpuvm_lookup(&c->vm, ib->gpu_va) & GPU_PTE_VALID) {
                if (fence_out) {
                    seq = ++c->fence_seq;
                }

                ok = 1;
            }
#endif
        }
    }

    kmutex_unlock(&s_gpu_mtx);

    if (!ok) {
        return 0;
    }

    if (fence_out) {
        if (!w32_uok(fence_out, 8, 1)) {
            return 0;
        }

        *(u64 *)fence_out = FENCE_MEC_FLAG | seq;
    }

    return 1;
}

u64 PetraGpuDestroyIB(u64 *a)
{
    u64 h = a[0], ib_h = a[1];

    if (ib_h < 1 || ib_h > MAX_CTX_IBS) {
        return 0;
    }

    kmutex_lock(&s_gpu_mtx);

    GpuCtx *c = ctx_lookup(h);
    if (!c || !c->ibs[ib_h - 1].used || c->ibs[ib_h - 1].draining) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    GpuCtxIb *ib = &c->ibs[ib_h - 1];
    ib->draining = 1;
    u32 *target_cpu = ib->cpu;
    u32 cgen = c->gen;

    if (c->live && c->used_mec) {
        u64 wait_seq = ib->last_fence;
        if (!wait_seq) {
            /* Unfenced VMID 0 SubmitIB: emit a fresh MEC0 barrier fence before unmap/free. */
            wait_seq = mec0_emit_barrier_fence();
            if (!wait_seq) {
                ib->draining = 0;
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            ib->last_fence = wait_seq;
        }

        u64 deadline = time_us() + 5000000ull;
        while (!mec0_wait_fence_ex(wait_seq, 0u, 1, 0)) {
            u64 now = time_us();
            if (now >= deadline) {
                ib->draining = 0;
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            u32 rem_ms = (u32)((deadline - now + 999ull) / 1000ull);
            if (rem_ms > 5000u) {
                rem_ms = 5000u;
            }

            kmutex_unlock(&s_gpu_mtx);
            int ok = mec0_wait_fence_ex(wait_seq, rem_ms, 1, 0);
            kmutex_lock(&s_gpu_mtx);

            c = ctx_lookup(h);
            if (!c || c->gen != cgen || !c->ibs[ib_h - 1].used ||
                c->ibs[ib_h - 1].cpu != target_cpu) {
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            ib = &c->ibs[ib_h - 1];

            if (!ok) {
                ib->draining = 0;
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }
        }
    }

    if (c->vmid >= 1u) {
        gpuvm_unmap(&c->vm, ib->gpu_va, ib->npages);

        if (c->live) {
            if (!amdgpu_flush_gcvm_tlb(c->vmid)) {
                gpu_mark_all_rings_failed("DestroyIB VMID TLB flush timeout");
                /* Keep ib->used=1 & draining=1 so fixed VA slot and DMA pages are retained. */
                kmutex_unlock(&s_gpu_mtx);
                return 0;
            }

            s_vmid_dirty[c->vmid] = 0;
        }
    } else if (c->live) {
        if (!amdgpu_gart_unmap(ib->gart_off, ib->npages)) {
            gpu_mark_all_rings_failed("DestroyIB GART TLB flush timeout");
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        if (s_live_gart) {
            vram_free(s_live_gart, ib->gart_off, ib->npages * GPU_PAGE_SIZE);
        }
    }

#if AMDGPU_DIAG
    else {
        gpuvm_unmap(&c->vm, ib->gpu_va, ib->npages);
    }
#endif
    dma_free(ib->cpu, ib->npages);
    ib->used = 0;
    ib->draining = 0;
    kmutex_unlock(&s_gpu_mtx);
    return 1;
}

u64 PetraGpuPresentWindow(u64 *a)
{
    u64 h = a[0], desc_u = a[1];

    if (!w32_uok(desc_u, sizeof(PetraGpuPresentAbi), 0)) {
        return 0;
    }

    PetraGpuPresentAbi d;
    memcpy(&d, (const void *)desc_u, sizeof d);

    if (d.size < sizeof(PetraGpuPresentAbi)) {
        return 0;
    }

    GpuCtx *c = ctx_lookup(h);
    if (!c) {
        return 0;
    }

    Window *wm = NULL;
    i32 ox = 0, oy = 0;
    Rect clip;

    if (!gui32_hwnd_target(d.hwnd, &wm, &ox, &oy, &clip) || !wm) {
        return 0;
    }

    if (d.flags & PETRAGPU_PRESENT_QUERY) {
        return (c->live && amdgpu_disp_is_active()) ? 1 : 0;
    }

    if (!c->live || !amdgpu_disp_is_active()) {
        return 0;
    }

    if (!d.width || !d.height || d.width > 4096u || d.height > 4096u) {
        return 0;
    }

    if ((d.vram_off & 3u) || (d.pitch_bytes & 3u) || d.pitch_bytes < d.width * 4u ||
        d.pitch_bytes > 4096u * 4u) {
        return 0;
    }

    if (d.format > PETRAGPU_FMT_RGBA) {
        return 0;
    }

    u64 bytes = (u64)d.height * (u64)d.pitch_bytes;
    if (d.vram_off + bytes < d.vram_off) {
        return 0;
    }

    /* Validate VRAM ownership and gfx_fence against this context's last GFX0 submit. */
    kmutex_lock(&s_gpu_mtx);
    c = ctx_lookup(h);
    int owned = 0, vslot = -1;

    if (c && c->live && c->vrams) {
        for (int i = 0; i < MAX_CTX_VRAM; i++) {
            if (c->vrams[i].used && d.vram_off >= c->vrams[i].vram_pa &&
                d.vram_off + bytes <= c->vrams[i].vram_pa + c->vrams[i].size) {
                owned = 1;
                vslot = i;
                break;
            }
        }

        if (owned && d.gfx_fence) {
            u64 fmask = FENCE_GFX_FLAG | FENCE_MEC_FLAG;
            u64 gseq = d.gfx_fence & ~fmask;

            u64 max_gseq = c->last_gfx_fence & ~fmask;
            if ((d.gfx_fence & FENCE_MEC_FLAG) || gseq > max_gseq) {
                owned = 0;
            } else {
                d.gfx_fence = gseq ? (FENCE_GFX_FLAG | gseq) : 0ull;
            }
        }

        if (owned && vslot >= 0) {
            c->vrams[vslot].presented = 1;
        }
    }

    kmutex_unlock(&s_gpu_mtx);

    if (!owned) {
        return 0;
    }

    /* Re-resolve HWND after unlocking s_gpu_mtx (another thread could have destroyed it). */
    if (!gui32_hwnd_target(d.hwnd, &wm, &ox, &oy, &clip) || !wm) {
        return 0;
    }

    u64 vram_mc = amdgpu_disp_vram_mc(d.vram_off);
    int vsync = (d.flags & PETRAGPU_PRESENT_VSYNC) != 0;
    int premul_alpha = (d.flags & PETRAGPU_PRESENT_PREMUL_ALPHA) != 0;
    int swap_rb = (d.format == PETRAGPU_FMT_RGBA) ? 1 : 0;
    return wm_gpu_present(wm, c, d.vram_off, vram_mc, ox, oy, (i32)d.width, (i32)d.height,
                          d.pitch_bytes / 4u, swap_rb, premul_alpha, d.gfx_fence, vsync)
               ? 1
               : 0;
}

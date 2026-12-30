/* nvgpu_syscall.c -- Ring-3 petranv.dll syscalls for NVIDIA Ampere (GA102).
 *
 * Implements all 18 PetraNv* syscalls with per-process context/pin caps,
 * TOCTOU-free user copies, BAR1 WC mapping, RO fence page mapping (64-bit
 * and 32-bit WoW64), pin quarantine on teardown timeout, and process exit cleanup.
 */
#include "nvgpu_int.h"
#include "petragpu_abi.h"
#include "gui.h"

NvCtx *g_nv_ctxs[NV_MAX_CTXS];

#define NV_CTX_PAGES    ((sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE)
#define NV_VRAMS_PAGES  ((sizeof(NvCtxVram) * NV_MAX_CTX_VRAM + PAGE_SIZE - 1ull) / PAGE_SIZE)
#define NV_VMAPS_PAGES  ((sizeof(NvCtxVmap) * NV_MAX_CTX_VMAPS + PAGE_SIZE - 1ull) / PAGE_SIZE)
#define NV_VMMAPS_PAGES ((sizeof(NvCtxVmMap) * NV_MAX_CTX_VMMAPS + PAGE_SIZE - 1ull) / PAGE_SIZE)

/* Offset into GPU_FENCE_AREA so NVIDIA RO fence pages never collide with AMD slots
   if both drivers are ever exercised in the same diagnostic process. */
#define NV_FENCE_AREA_BASE_PAGES 64ull
#define NV_SIM_VRAM_SIZE         (256ull << 20)

static u32 s_nv_ctx_gen;
static u64 s_nv_sim_vram_next = 0x00100000ull;

/* ------------------------------------------- Per-process helpers */

static int nv_proc_ctx_count(const Process *p)
{
    int n = 0;
    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (g_nv_ctxs[i] && g_nv_ctxs[i]->used && g_nv_ctxs[i]->owner == p) {
            n++;
        }
    }
    return n;
}

static u32 nv_proc_pin_count(const Process *p)
{
    u32 n = p ? p->gpu_quar_pins : 0u;
    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (g_nv_ctxs[i] && g_nv_ctxs[i]->used && g_nv_ctxs[i]->owner == p) {
            n += g_nv_ctxs[i]->pin_count;
        }
    }
    return n;
}

static u64 nv_proc_pinned_pages(const Process *p)
{
    u64 n = 0;
    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (g_nv_ctxs[i] && g_nv_ctxs[i]->used && g_nv_ctxs[i]->owner == p) {
            n += g_nv_ctxs[i]->pinned_pages;
        }
    }
    return n;
}
static u32 s_nv_quarantined_procs;

static void nv_quarantine_proc(Process *p)
{
    s_nv_quarantined_procs++;

    if (!p) {
        return;
    }

    if (!p->gpu_quarantined) {
        p->gpu_quarantined = 1;
        kprintf("nvgpu: quarantined pid %u (%s); user pages retained safely on exit\n", p->pid,
                p->name);
    }
}

int nvgpu_has_active_ctx(void)
{
    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (g_nv_ctxs[i]) {
            return 1;
        }
    }
    return 0;
}

int nvgpu_has_quarantined_ctx(void) { return s_nv_quarantined_procs != 0u; }

int nvgpu_proc_is_quarantined(Process *p) { return (p && p->gpu_quarantined) ? 1 : 0; }

static NvCtx *nv_ctx_lookup(u64 h)
{
    if (h < 1 || h > NV_MAX_CTXS) {
        return NULL;
    }

    NvCtx *c = g_nv_ctxs[h - 1];
    if (!c || !c->used || c->dying || c->owner != g_proc) {
        return NULL;
    }

    return c;
}

static void nv_ctx_free_arrays(NvCtx *c)
{
    if (c->vrams) {
        pages_free(c->vrams, NV_VRAMS_PAGES);
        c->vrams = NULL;
    }

    if (c->vmaps) {
        pages_free(c->vmaps, NV_VMAPS_PAGES);
        c->vmaps = NULL;
    }

    if (c->vmmaps) {
        pages_free(c->vmmaps, NV_VMMAPS_PAGES);
        c->vmmaps = NULL;
    }
}

static int nv_ctx_alloc_arrays(NvCtx *c)
{
    c->vrams = (NvCtxVram *)pages_alloc(NV_VRAMS_PAGES, 1);
    c->vmaps = (NvCtxVmap *)pages_alloc(NV_VMAPS_PAGES, 1);

    c->vmmaps = (NvCtxVmMap *)pages_alloc(NV_VMMAPS_PAGES, 1);
    if (!c->vrams || !c->vmaps || !c->vmmaps) {
        nv_ctx_free_arrays(c);
        return 0;
    }

    return 1;
}

/* Caller holds g_nv_mtx. Releases g_nv_mtx across channel fence drains. */
static void nv_ctx_destroy_locked(int slot, int unpin_live)
{
    NvCtx *c = g_nv_ctxs[slot];
    if (!c || !c->used || c->dying) {
        return;
    }

    c->dying = 1;

    int live = c->live;
    Process *own = c->owner;

    /* Detach any windows presenting VRAM from this context before freeing backing blocks. */
    if (wm_gpu_detach(c, 0ull, ~0ull)) {
        (void)nvgpu_comp_wait_comp(500u);
    }

    nvgpu_comp_unmap_wsi(c, 0ull, ~0ull);

    /* Drain any in-flight fences on every active channel before freeing backing pages. */
    u64 wait_fences[NV_MAX_CHANS_PER_CTX];
    int need_wait = 0;
    for (int i = 0; i < NV_MAX_CHANS_PER_CTX; i++) {
        wait_fences[i] = (live && c->chans[i].used) ? c->chans[i].last_fence : 0ull;
        if (wait_fences[i]) {
            need_wait = 1;
        }
    }

    int drain_ok = 1;

    if (need_wait) {
        kmutex_unlock(&g_nv_mtx);
        for (int i = 0; i < NV_MAX_CHANS_PER_CTX; i++) {
            if (wait_fences[i] && !nvgpu_chan_wait(&c->chans[i], wait_fences[i], 5000u)) {
                drain_ok = 0;
            }
        }
        kmutex_lock(&g_nv_mtx);
    }

    c->used = 0;

    /* Unmap user fence pages and destroy channels. */
    for (int i = 0; i < NV_MAX_CHANS_PER_CTX; i++) {
        if (!c->chans[i].used) {
            continue;
        }

        if (c->chans[i].fence_uva && unpin_live && g_proc == own) {
            vm_unmap(c->chans[i].fence_uva, 1);
            c->chans[i].fence_uva = 0;
        }

        if (drain_ok) {
            nvgpu_chan_destroy(c, &c->chans[i]);
        }
    }

    /* Unmap BAR1 WC mappings from user address space. */
    if (c->vmaps) {
        for (int i = 0; i < NV_MAX_CTX_VMAPS; i++) {
            if (!c->vmaps[i].used) {
                continue;
            }

            if (unpin_live && g_proc == own) {
                vm_unmap(c->vmaps[i].user_va, c->vmaps[i].npages);
            }

            c->vmaps[i].used = 0;
        }
    }

    /* Unmap all GMMU mappings and release pinned user pages if drain & TLB flush succeeded. */
    int tlb_ok = 1;

    if (c->vmmaps) {
        for (u32 i = 0; i < c->vmmap_count; i++) {
            nvgpu_vm_unmap(&c->vm, c->vmmaps[i].gpu_va, c->vmmaps[i].npages);
        }
    }

    if (live && nvgpu_is_live()) {
        tlb_ok = nvgpu_vm_flush_tlb(&c->vm);
    }

    if (c->vmmaps) {
        for (u32 i = 0; i < c->vmmap_count; i++) {
            if (c->vmmaps[i].is_user && c->vmmaps[i].pin_id) {
                if (drain_ok && tlb_ok) {
                    if (unpin_live) {
                        vm_unpin(c->vmmaps[i].pin_id);
                    }
                } else if (live) {
                    if (own) {
                        own->gpu_quar_pins++;
                    }

                    nv_quarantine_proc(own);
                }
            }
        }
        c->vmmap_count = 0;
    }

    /* Free GSP-RM client/vaspace objects BEFORE destroying the GMMU page directory. */
    nvgpu_rm_ctx_free(c);

    if (drain_ok && tlb_ok) {
        nvgpu_vm_destroy(&c->vm);
    } else if (live) {
        nv_quarantine_proc(own);
    }

    /* Release owned VRAM blocks back to the global allocators only when both drain & TLB succeeded.
     */
    if (c->vrams) {
        for (int i = 0; i < NV_MAX_CTX_VRAM; i++) {
            if (!c->vrams[i].used) {
                continue;
            }

            if (live && drain_ok && tlb_ok) {
                NvVramAlloc *al = c->vrams[i].visible ? g_nv_vram_vis : g_nv_vram_hi;
                if (al) {
                    nv_vram_free_blk(al, c->vrams[i].vram_off);
                }
            }

            c->vrams[i].used = 0;
        }
    }

    nv_ctx_free_arrays(c);
    g_nv_ctxs[slot] = NULL;
    pages_free(c, NV_CTX_PAGES);
}

void nvgpu_proc_exit(Process *p)
{
    if (!p) {
        return;
    }

    kmutex_lock(&g_nv_mtx);
    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (g_nv_ctxs[i] && g_nv_ctxs[i]->used && g_nv_ctxs[i]->owner == p &&
            g_nv_ctxs[i]->pid == p->pid) {
            nv_ctx_destroy_locked(i, 0);
        }
    }
    kmutex_unlock(&g_nv_mtx);
}

int nvgpu_destroy_all_ctxs_timeout(u32 timeout_ms)
{
    if (!kmutex_lock_timeout(&g_nv_mtx, timeout_ms)) {
        kprintf("nvgpu: kexec quiesce timed out waiting for g_nv_mtx (%u ms)\n", timeout_ms);
        return 0;
    }

    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (g_nv_ctxs[i] && g_nv_ctxs[i]->used) {
            nv_ctx_destroy_locked(i, 0);
        }
    }
    nvgpu_vram_scrub_shutdown();
    kmutex_unlock(&g_nv_mtx);
    return !nvgpu_has_quarantined_ctx();
}

void nvgpu_destroy_all_ctxs(void)
{
    kmutex_lock(&g_nv_mtx);
    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (g_nv_ctxs[i] && g_nv_ctxs[i]->used) {
            nv_ctx_destroy_locked(i, 0);
        }
    }
    nvgpu_vram_scrub_shutdown();
    kmutex_unlock(&g_nv_mtx);
}

/* ------------------------------------------- Info & Memory Query Syscalls */

u64 PetraNvGetInfo(u64 *a)
{
    u64 out_u = a[0];
    if (!w32_uok(out_u, sizeof(PetraNvInfoAbi), 1)) {
        return 0;
    }

    NvGpuInfo gi;
    nvgpu_probe(&gi);

    PetraNvInfoAbi info;
    memset(&info, 0, sizeof info);
    info.size = (petranv_u32)sizeof(PetraNvInfoAbi);
    info.present = (petranv_u32)(gi.present ? 1u : 0u);
    info.live = (petranv_u32)(nvgpu_is_live() ? 1u : 0u);
    info.chipset = gi.chipset ? gi.chipset : 0x172u;
    info.vendor_id = gi.present ? gi.vendor : (u16)PCI_VENDOR_NVIDIA;
    info.device_id = gi.present ? gi.device : (u16)PCI_DEV_NV_RTX3080_10G;
    info.pci_rev = gi.rev;
    info.pci_bus = gi.bus;
    info.pci_dev = gi.dev;
    info.pci_func = gi.func;
    info.pcie_gen = gi.pcie_gen;
    info.pcie_width = gi.pcie_width;
    info.has_rebar = (petranv_u32)(gi.has_rebar ? 1u : 0u);
    info.rebar_cur_mb = gi.rebar_cur_mb;

    if (nvgpu_is_live() && g_nv_vram_vis) {
        info.vram_vis_size = g_nv_vram_vis->total;
        info.vram_size = g_nv_vram_vis->total + (g_nv_vram_hi ? g_nv_vram_hi->total : 0ull);
    } else {
        info.vram_size = gi.vram_size;
        info.vram_vis_size = gi.bar1_size;
    }

    info.bar0_size = gi.bar0_size;
    info.bar3_size = gi.bar3_size;
    info.cls_gpfifo = NV_CLS_GPFIFO_A;
    info.cls_eng3d = NV_CLS_AMPERE_B;
    info.cls_compute = NV_CLS_COMPUTE_B;
    info.cls_copy = NV_CLS_DMA_COPY_B;
    info.cls_m2mf = NV_CLS_I2M_B;
    info.cls_eng2d = NV_CLS_TWOD_A;
    info.sm_count = g_nv_gsp.sm_count ? g_nv_gsp.sm_count : 68u;
    info.gpc_count = g_nv_gsp.gpc_count ? g_nv_gsp.gpc_count : 6u;
    info.tpc_count = g_nv_gsp.tpc_count ? g_nv_gsp.tpc_count : 34u;
    info.l2_cache_size = g_nv_gsp.l2_cache_size ? g_nv_gsp.l2_cache_size : (5u << 20);
    info.max_warps_per_sm = g_nv_gsp.max_warps_per_sm ? g_nv_gsp.max_warps_per_sm : 48u;
    info.temp_c = nvgpu_read_temp_c();
    info.fb_bus_width = g_nv_gsp.fb_bus_width ? g_nv_gsp.fb_bus_width : 320u;
    kstrlcpy(info.name, gi.present ? gi.name : "NVIDIA GA102 (Simulated)", sizeof info.name);

    memcpy((void *)out_u, &info, sizeof info);
    return 1;
}

u64 PetraNvQueryMem(u64 *a)
{
    u64 out_u = a[0];
    if (!w32_uok(out_u, sizeof(PetraNvMemInfoAbi), 1)) {
        return 0;
    }

    PetraNvMemInfoAbi mem;
    memset(&mem, 0, sizeof mem);
    mem.size = (petranv_u32)sizeof(PetraNvMemInfoAbi);

    kmutex_lock(&g_nv_mtx);

    if (nvgpu_is_live() && g_nv_vram_vis) {
        u64 vis_tot = g_nv_vram_vis->total;
        u64 vis_free =
            (vis_tot > g_nv_vram_vis->used_bytes) ? (vis_tot - g_nv_vram_vis->used_bytes) : 0ull;
        u64 hi_tot = g_nv_vram_hi ? g_nv_vram_hi->total : 0ull;
        u64 hi_free = (g_nv_vram_hi && hi_tot > g_nv_vram_hi->used_bytes)
                          ? (hi_tot - g_nv_vram_hi->used_bytes)
                          : 0ull;
        mem.vram_vis_total = vis_tot;
        mem.vram_vis_free = vis_free;
        mem.vram_total = vis_tot + hi_tot;
        mem.vram_free = vis_free + hi_free;
    } else {
        mem.vram_total = NV_SIM_VRAM_SIZE;
        mem.vram_free = NV_SIM_VRAM_SIZE;
        mem.vram_vis_total = NV_SIM_VRAM_SIZE;
        mem.vram_vis_free = NV_SIM_VRAM_SIZE;
    }

    mem.gtt_budget = NV_MAX_PROC_PIN_PAGES * PAGE_SIZE; /* 2 GB host-RAM pin budget */
    kmutex_unlock(&g_nv_mtx);

    if (!w32_uok(out_u, sizeof(PetraNvMemInfoAbi), 1)) {
        return 0;
    }

    memcpy((void *)out_u, &mem, sizeof mem);
    return 1;
}

int nvgpu_query_mem_stat(void *out_abi)
{
    if (!out_abi || !nvgpu_is_live() || !g_nv_vram_vis) {
        return 0;
    }

    PetraGpuMemStatAbi *out = (PetraGpuMemStatAbi *)out_abi;
    kmutex_lock(&g_nv_mtx);

    if (!nvgpu_is_live() || !g_nv_vram_vis) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    u64 vis_tot = g_nv_vram_vis->total;
    u64 vis_used = g_nv_vram_vis->used_bytes;
    u64 vis_free = vis_tot > vis_used ? (vis_tot - vis_used) : 0ull;
    u64 hi_tot = g_nv_vram_hi ? g_nv_vram_hi->total : 0ull;
    u64 hi_used = g_nv_vram_hi ? g_nv_vram_hi->used_bytes : 0ull;
    u64 hi_free = hi_tot > hi_used ? (hi_tot - hi_used) : 0ull;

    out->live = 1u;
    out->vram_total = vis_tot + hi_tot;
    out->vram_free = vis_free + hi_free;
    out->vram_used = out->vram_total > out->vram_free ? (out->vram_total - out->vram_free) : 0ull;
    out->vram_max_alloc = hi_free > vis_free ? hi_free : vis_free;
    kstrlcpy(out->name, g_nv_info.name[0] ? g_nv_info.name : "NVIDIA GPU", sizeof out->name);

    for (int i = 0; i < NV_MAX_CTXS; i++) {
        NvCtx *c = g_nv_ctxs[i];
        if (!c || !c->used || !c->owner || !c->vrams) {
            continue;
        }

        u64 csum = 0;
        for (int j = 0; j < NV_MAX_CTX_VRAM; j++) {
            if (c->vrams[j].used) {
                csum += c->vrams[j].size;
            }
        }

        if (!csum) {
            continue;
        }

        out->vram_app += csum;
        u32 pid = c->owner->pid;
        u32 slot = out->nprocs;
        for (u32 k = 0; k < out->nprocs; k++) {
            if (out->proc_pid[k] == pid) {
                slot = k;
                break;
            }
        }

        if (slot == out->nprocs && out->nprocs < PETRAGPU_MEMSTAT_MAX_PROCS) {
            out->proc_pid[slot] = pid;
            out->nprocs++;
        }

        if (slot < PETRAGPU_MEMSTAT_MAX_PROCS) {
            out->proc_vram[slot] += csum;
        }
    }

    kmutex_unlock(&g_nv_mtx);
    return 1;
}

/* ------------------------------------------- Context Lifecycle Syscalls */

u64 PetraNvCreateContext(u64 *a)
{
    u64 flags = a[0];
    u64 out_h = a[1];
    (void)flags;

    if (!w32_uok(out_h, 8, 1)) {
        return 0;
    }

    if (g_nv_quiesced) {
        return 0;
    }

    /* Lazy-init GPU hardware under g_nv_mtx on first context creation if NVIDIA card is present. */
    kmutex_lock(&g_nv_mtx);

    if (g_nv_quiesced) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (nvgpu_probe(NULL) && !nvgpu_is_live() && !g_nv_gsp.attempted) {
        (void)nvgpu_init();
    }

    if (nv_proc_ctx_count(g_proc) >= NV_MAX_PROC_CTXS) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int slot = -1;
    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (!g_nv_ctxs[i]) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    NvCtx *c = (NvCtx *)pages_alloc(NV_CTX_PAGES, 1);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (!nv_ctx_alloc_arrays(c)) {
        pages_free(c, NV_CTX_PAGES);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    c->live = nvgpu_is_live();

    if (!nvgpu_rm_ctx_alloc(c)) {
        nv_ctx_free_arrays(c);
        pages_free(c, NV_CTX_PAGES);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    c->used = 1;
    c->gen = ++s_nv_ctx_gen;
    c->owner = g_proc;
    c->pid = g_proc ? g_proc->pid : 0u;
    g_nv_ctxs[slot] = c;
    kmutex_unlock(&g_nv_mtx);

    if (!w32_uok(out_h, 8, 1)) {
        return 0;
    }

    *(u64 *)out_h = (u64)(slot + 1);
    return 1;
}

u64 PetraNvDestroyContext(u64 *a)
{
    u64 h = a[0];
    if (h < 1 || h > NV_MAX_CTXS) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    nv_ctx_destroy_locked((int)(h - 1), 1);
    kmutex_unlock(&g_nv_mtx);
    return 1;
}

/* ------------------------------------------- VRAM Allocation & BAR1 Mapping */

u64 PetraNvAllocVram(u64 *a)
{
    u64 h = a[0], size = a[1], align = a[2], flags = a[3], out_off = a[4];

    if (!size || !w32_uok(out_off, 8, 1)) {
        return 0;
    }

    if (flags & ~(u64)(PETRANV_ALLOC_VRAM_VIS | PETRANV_ALLOC_ZERO)) {
        return 0;
    }

    if (align == 0) {
        align = NV_GMMU_PAGE_SIZE;
    }

    if ((align & (align - 1ull)) != 0 || align > (64ull << 20)) {
        return 0;
    }

    if (align < NV_GMMU_PAGE_SIZE) {
        align = NV_GMMU_PAGE_SIZE;
    }

    u64 aligned_sz = (size + NV_GMMU_PAGE_SIZE - 1ull) & ~(NV_GMMU_PAGE_SIZE - 1ull);
    if (!aligned_sz || aligned_sz < size || aligned_sz > (4ull << 30)) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int vslot = -1;
    for (int i = 0; i < NV_MAX_CTX_VRAM; i++) {
        if (!c->vrams[i].used) {
            vslot = i;
            break;
        }
    }

    if (vslot < 0) {
        kprintf("nvgpu: PetraNvAllocVram denied: ctx vram table full (%u)\n", NV_MAX_CTX_VRAM);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int want_vis = (flags & PETRANV_ALLOC_VRAM_VIS) != 0;
    u64 off = 0;

    if (c->live) {
        NvVramAlloc *al = want_vis ? g_nv_vram_vis : (g_nv_vram_hi ? g_nv_vram_hi : g_nv_vram_vis);
        if (!al) {
            kmutex_unlock(&g_nv_mtx);
            return 0;
        }

        want_vis = (al == g_nv_vram_vis);

        off = nv_vram_alloc_blk(al, aligned_sz, align);
        if (off == ~0ull) {
            if (!want_vis && al == g_nv_vram_hi && g_nv_vram_vis) {
                off = nv_vram_alloc_blk(g_nv_vram_vis, aligned_sz, align);
                want_vis = 1;
            }

            if (off == ~0ull) {
                kprintf("nvgpu: PetraNvAllocVram OOM (vis=%d sz=%llu KB align=%llu KB exts=%u/%u "
                        "used=%llu/%llu MB)\n",
                        want_vis, aligned_sz >> 10, align >> 10, al->count, NV_VRAM_MAX_EXTENTS,
                        al->used_bytes >> 20, al->total >> 20);
                kmutex_unlock(&g_nv_mtx);
                return 0;
            }
        }

        /* Always scrub both visible and high VRAM allocations to prevent cross-process
           disclosure and stale framebuffer flashes from previously closed apps. */
        int scrubbed = 0;

        if (want_vis && g_nv_bar1 && nv_span_ok(off, aligned_sz, g_nv_bar1_map_size)) {
            memset((void *)(g_nv_bar1 + off), 0, (usize)aligned_sz);
            nv_fb_flush();
            scrubbed = 1;
        } else {
            scrubbed = nvgpu_vram_zero_ce(off, aligned_sz);
        }

        if (!scrubbed) {
            NvVramAlloc *al_free = want_vis ? g_nv_vram_vis : g_nv_vram_hi;
            if (al_free) {
                nv_vram_free_blk(al_free, off);
            }

            kprintf("nvgpu: PetraNvAllocVram scrub failed (vis=%d off=0x%llx sz=%llu KB)\n",
                    want_vis, off, aligned_sz >> 10);
            kmutex_unlock(&g_nv_mtx);
            return 0;
        }
    } else {
        u64 cand = (s_nv_sim_vram_next + align - 1ull) & ~(align - 1ull);
        if (cand + aligned_sz > NV_SIM_VRAM_SIZE) {
            s_nv_sim_vram_next = 0x00100000ull;
            cand = (s_nv_sim_vram_next + align - 1ull) & ~(align - 1ull);
        }

        off = cand;
        s_nv_sim_vram_next = cand + aligned_sz;
        want_vis = 1;
    }

    c->vrams[vslot].used = 1;
    c->vrams[vslot].visible = want_vis;
    c->vrams[vslot].vram_off = off;
    c->vrams[vslot].size = aligned_sz;
    kmutex_unlock(&g_nv_mtx);

    if (!w32_uok(out_off, 8, 1)) {
        return 0;
    }

    *(u64 *)out_off = off;
    return 1;
}

u64 PetraNvFreeVram(u64 *a)
{
    u64 h = a[0], vram_off = a[1];
    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    for (int i = 0; i < NV_MAX_CTX_VRAM; i++) {
        if (!c->vrams[i].used || c->vrams[i].vram_off != vram_off) {
            continue;
        }

        u64 sz = c->vrams[i].size;
        u64 end = vram_off + sz;

        /* Detach from GPU desktop compositor before unmapping/freeing presented VRAM. */
        if (c->vrams[i].presented) {
            if (wm_gpu_detach(c, vram_off, sz)) {
                (void)nvgpu_comp_wait_comp(500u);
            }

            nvgpu_comp_unmap_wsi(c, vram_off, sz);
            c->vrams[i].presented = 0;
        }

        /* Unmap any active CPU BAR1 mappings overlapping this VRAM block. */
        for (int m = 0; m < NV_MAX_CTX_VMAPS; m++) {
            if (!c->vmaps[m].used) {
                continue;
            }

            u64 m0 = c->vmaps[m].vram_off;

            u64 m1 = m0 + c->vmaps[m].npages * PAGE_SIZE;
            if (m0 < end && m1 > vram_off) {
                vm_unmap(c->vmaps[m].user_va, c->vmaps[m].npages);
                c->vmaps[m].used = 0;
            }
        }

        /* Unmap any active GMMU mappings pointing at this VRAM block (compact in-place). */
        int unmapped_vm = 0;
        u32 wr = 0;
        for (u32 rd = 0; rd < c->vmmap_count; rd++) {
            if (!c->vmmaps[rd].is_user) {
                u64 m0 = c->vmmaps[rd].vram_off;

                u64 m1 = m0 + c->vmmaps[rd].npages * NV_GMMU_PAGE_SIZE;
                if (m0 < end && m1 > vram_off) {
                    nvgpu_vm_unmap(&c->vm, c->vmmaps[rd].gpu_va, c->vmmaps[rd].npages);
                    unmapped_vm = 1;
                    continue;
                }
            }

            if (wr != rd) {
                c->vmmaps[wr] = c->vmmaps[rd];
            }

            wr++;
        }
        c->vmmap_count = wr;
        int tlb_ok = 1;

        if ((unmapped_vm || c->tlb_dirty) && c->live && nvgpu_is_live()) {
            tlb_ok = nvgpu_vm_flush_tlb(&c->vm);
            if (tlb_ok) {
                c->tlb_dirty = 0;
            } else {
                c->tlb_dirty = 1;
            }
        }

        if (c->live && tlb_ok) {
            NvVramAlloc *al = c->vrams[i].visible ? g_nv_vram_vis : g_nv_vram_hi;
            if (al) {
                nv_vram_free_blk(al, vram_off);
            }
        }

        c->vrams[i].used = 0;
        kmutex_unlock(&g_nv_mtx);
        return tlb_ok ? 1 : 0;
    }

    kmutex_unlock(&g_nv_mtx);
    return 0;
}

u64 PetraNvMapVram(u64 *a)
{
    u64 h = a[0], vram_off = a[1], size = a[2], out_uva = a[3];

    if (!size || size > (4ull << 30) || (vram_off & 0xFFFull) || !w32_uok(out_uva, 8, 1)) {
        return 0;
    }

    u64 npages = (size + PAGE_SIZE - 1ull) / PAGE_SIZE;

    u64 bytes = npages * PAGE_SIZE;
    if (!npages || vram_off + bytes < vram_off) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int owned = 0;
    for (int i = 0; i < NV_MAX_CTX_VRAM; i++) {
        if (c->vrams[i].used && c->vrams[i].visible && vram_off >= c->vrams[i].vram_off &&
            vram_off + bytes <= c->vrams[i].vram_off + c->vrams[i].size) {
            owned = 1;
            break;
        }
    }

    if (!owned ||
        (c->live && (!g_nv_info.bar1_pa || !nv_span_ok(vram_off, bytes, g_nv_bar1_map_size))) ||
        (IS_WOW64 && vram_off + bytes > WOW64_GPU_VRAM_MAP_SIZE)) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int mslot = -1;
    for (int i = 0; i < NV_MAX_CTX_VMAPS; i++) {
        if (!c->vmaps[i].used) {
            if (mslot < 0) {
                mslot = i;
            }

            continue;
        }

        u64 m0 = c->vmaps[i].vram_off;

        u64 m1 = m0 + c->vmaps[i].npages * PAGE_SIZE;
        if (vram_off < m1 && vram_off + bytes > m0) {
            kmutex_unlock(&g_nv_mtx);
            return 0;
        }
    }

    if (mslot < 0) {
        kprintf("nvgpu: PetraNvMapVram denied: vmaps table full (%u)\n", NV_MAX_CTX_VMAPS);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    u64 uva = GPU_VRAM_MAP_AREA + vram_off;

    int mapped = c->live ? vm_map_phys(uva, g_nv_info.bar1_pa + vram_off, npages,
                                       PTE_W | PTE_NX | VM_CACHE_WC)
                         : vm_map(uva, npages, PTE_W | PTE_NX);
    if (!mapped) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    c->vmaps[mslot].used = 1;
    c->vmaps[mslot].vram_off = vram_off;
    c->vmaps[mslot].user_va = uva;
    c->vmaps[mslot].npages = npages;
    kmutex_unlock(&g_nv_mtx);

    if (!w32_uok(out_uva, 8, 1)) {
        return 0;
    }

    *(u64 *)out_uva = IS_WOW64 ? (u64)(u32)uva : uva;
    return 1;
}

u64 PetraNvUnmapVram(u64 *a)
{
    u64 h = a[0], uva = a[1];

    if (!uva) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    for (int i = 0; i < NV_MAX_CTX_VMAPS; i++) {
        if (c->vmaps[i].used && c->vmaps[i].user_va == uva) {
            vm_unmap(uva, c->vmaps[i].npages);
            c->vmaps[i].used = 0;
            kmutex_unlock(&g_nv_mtx);
            return 1;
        }
    }
    kmutex_unlock(&g_nv_mtx);
    return 0;
}

/* ------------------------------------------- GMMU Virtual Memory Syscalls */

/* Sorted O(log N) per-context VA mapping tracker (c->vmmaps[0..vmmap_count-1]). */
static u32 nv_vmmap_lower_bound(const NvCtx *c, u64 gpu_va)
{
    u32 lo = 0, hi = c->vmmap_count;
    while (lo < hi) {
        u32 mid = lo + ((hi - lo) >> 1);
        if (c->vmmaps[mid].gpu_va < gpu_va) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* Returns 0 on OK (*out_pos = insertion index), -1 bad VA, -2 table full, -3 overlap. */
static int nv_vmmap_check_insert(const NvCtx *c, u64 gpu_va, u64 bytes, int need_slot, u32 *out_pos)
{
    if (!c->vmmaps || !bytes || (gpu_va & 0xFFFull)) {
        return -1;
    }

    if (gpu_va + bytes < gpu_va || gpu_va + bytes > NV_GMMU_VA_LIMIT) {
        return -1;
    }

    /* Keep user GPU VAs outside kernel-private channel window and RM reserved PDE range. */
    if (gpu_va < NV_CHAN_PRIV_GVA_END && gpu_va + bytes > NV_CHAN_PRIV_GVA_BASE) {
        return -1;
    }

    if (gpu_va < NV_VM_RSVD_GVA_END && gpu_va + bytes > NV_VM_RSVD_GVA_BASE) {
        return -1;
    }

    if (need_slot && c->vmmap_count >= NV_MAX_CTX_VMMAPS) {
        return -2;
    }

    u32 pos = nv_vmmap_lower_bound(c, gpu_va);
    if (pos > 0) {
        u64 prev_end = c->vmmaps[pos - 1u].gpu_va + c->vmmaps[pos - 1u].npages * NV_GMMU_PAGE_SIZE;
        if (prev_end > gpu_va) {
            return -3;
        }
    }

    if (pos < c->vmmap_count && gpu_va + bytes > c->vmmaps[pos].gpu_va) {
        return -3;
    }

    if (out_pos) {
        *out_pos = pos;
    }

    return 0;
}

static void nv_vmmap_insert(NvCtx *c, u32 pos, const NvCtxVmMap *entry)
{
    if (pos < c->vmmap_count) {
        memmove(&c->vmmaps[pos + 1u], &c->vmmaps[pos],
                (usize)(c->vmmap_count - pos) * sizeof(NvCtxVmMap));
    }

    c->vmmaps[pos] = *entry;
    c->vmmap_count++;
}

static void nv_vmmap_erase_range(NvCtx *c, u32 first, u32 last)
{
    if (last <= first) {
        return;
    }

    if (last < c->vmmap_count) {
        memmove(&c->vmmaps[first], &c->vmmaps[last],
                (usize)(c->vmmap_count - last) * sizeof(NvCtxVmMap));
    }

    c->vmmap_count -= (last - first);
}

static int nv_pte_kind_allowed(u32 kind)
{
    /* Allow pitch linear (0x00), uncompressed Z/S (0x01..0x05), and generic
       uncompressed block-linear (0x06, 0xFE); reject compressible kinds. */
    return (kind <= NV_MMU_PTE_KIND_GENERIC_MEMORY || kind == 0xFEu);
}

u64 PetraNvVmMapVram(u64 *a)
{
    u64 h = a[0], gpu_va = a[1], vram_off = a[2], size = a[3];
    u32 pte_kind = (u32)(a[4] & 0xFFu);
    u32 flags = (u32)a[5];

    if (!size || size > (4ull << 30) || (gpu_va & 0xFFFull)) {
        return 0;
    }

    if (!nv_pte_kind_allowed(pte_kind)) {
        return 0;
    }

    if (flags & ~(u32)(PETRANV_VM_WRITE | PETRANV_VM_COHERENT | PETRANV_VM_VOLATILE |
                       PETRANV_VM_SPARSE | PETRANV_VM_NO_ATOMICS)) {
        return 0;
    }

    /* Cap per-call sparse PTE population to 256 MB so g_nv_mtx is never stalled. */
    if ((flags & PETRANV_VM_SPARSE) && size > (256ull << 20)) {
        return 0;
    }

    u64 npages = (size + NV_GMMU_PAGE_SIZE - 1ull) / NV_GMMU_PAGE_SIZE;
    u64 bytes = npages * NV_GMMU_PAGE_SIZE;

    if (!npages) {
        return 0;
    }

    if (!(flags & PETRANV_VM_SPARSE) && ((vram_off & 0xFFFull) || vram_off + bytes < vram_off)) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (!(flags & PETRANV_VM_SPARSE)) {
        int owned = 0;
        for (int i = 0; i < NV_MAX_CTX_VRAM; i++) {
            if (c->vrams[i].used && vram_off >= c->vrams[i].vram_off &&
                vram_off + bytes <= c->vrams[i].vram_off + c->vrams[i].size) {
                owned = 1;
                break;
            }
        }

        if (!owned) {
            kmutex_unlock(&g_nv_mtx);
            return 0;
        }
    }

    u32 pos = 0;

    int chk = nv_vmmap_check_insert(c, gpu_va, bytes, (flags & PETRANV_VM_SPARSE) == 0, &pos);
    if (chk != 0) {
        kprintf("nvgpu: PetraNvVmMapVram denied (%s, count=%u/%u) va=0x%llx sz=%llu KB\n",
                chk == -2 ? "table-full" : (chk == -3 ? "overlap" : "bounds"), c->vmmap_count,
                NV_MAX_CTX_VMMAPS, gpu_va, bytes >> 10);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (!nvgpu_vm_map_vram(&c->vm, gpu_va, vram_off, npages, (u8)pte_kind, flags)) {
        kprintf("nvgpu: PetraNvVmMapVram failed: nvgpu_vm_map_vram va=0x%llx np=%llu\n", gpu_va,
                npages);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (c->live && nvgpu_is_live()) {
        (void)nvgpu_vm_flush_tlb(&c->vm);
    }

    /* Sparse/PRT mappings pin no VRAM or host pages; omit them from c->vmmaps[] so
       subsequent subrange binds cleanly populate portions of a sparse VA range. */
    if (!(flags & PETRANV_VM_SPARSE)) {
        NvCtxVmMap ent;
        memset(&ent, 0, sizeof ent);
        ent.used = 1;
        ent.is_user = 0;
        ent.pte_kind = (u8)pte_kind;
        ent.pin_id = 0;
        ent.gpu_va = gpu_va;
        ent.vram_off = vram_off;
        ent.npages = npages;
        nv_vmmap_insert(c, pos, &ent);
    }

    kmutex_unlock(&g_nv_mtx);
    return 1;
}

u64 PetraNvVmMapUser(u64 *a)
{
    u64 h = a[0], gpu_va = a[1], user_va = a[2], size = a[3];
    u32 flags = (u32)a[4];

    if (!size || size > (4ull << 30) || (gpu_va & 0xFFFull) || (user_va & 0xFFFull)) {
        return 0;
    }

    if (flags & ~(u32)(PETRANV_VM_WRITE | PETRANV_VM_COHERENT | PETRANV_VM_VOLATILE |
                       PETRANV_VM_NO_ATOMICS)) {
        return 0;
    }

    u64 npages = (size + NV_GMMU_PAGE_SIZE - 1ull) / NV_GMMU_PAGE_SIZE;
    u64 bytes = npages * NV_GMMU_PAGE_SIZE;

    if (!npages) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    u32 pos = 0;

    int chk = nv_vmmap_check_insert(c, gpu_va, bytes, 1, &pos);
    if (chk != 0) {
        kprintf("nvgpu: PetraNvVmMapUser denied (%s, count=%u/%u) va=0x%llx sz=%llu KB\n",
                chk == -2 ? "table-full" : (chk == -3 ? "overlap" : "bounds"), c->vmmap_count,
                NV_MAX_CTX_VMMAPS, gpu_va, bytes >> 10);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (nv_proc_pin_count(g_proc) >= NV_MAX_PROC_PINS ||
        nv_proc_pinned_pages(g_proc) + npages > NV_MAX_PROC_PIN_PAGES) {
        kprintf("nvgpu: PetraNvVmMapUser denied for pid %u: pin cap reached\n",
                g_proc ? g_proc->pid : 0u);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int pin_id = vm_pin(user_va, npages, (flags & PETRANV_VM_WRITE) ? 1 : 0);
    if (!pin_id) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (!nvgpu_vm_map_user(&c->vm, gpu_va, g_proc->as, user_va, npages, 0,
                           flags | PETRANV_VM_COHERENT)) {
        vm_unpin(pin_id);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (c->live && nvgpu_is_live()) {
        (void)nvgpu_vm_flush_tlb(&c->vm);
    }

    NvCtxVmMap ent;
    memset(&ent, 0, sizeof ent);
    ent.used = 1;
    ent.is_user = 1;
    ent.pte_kind = 0;
    ent.pin_id = pin_id;
    ent.gpu_va = gpu_va;
    ent.vram_off = 0;
    ent.npages = npages;
    nv_vmmap_insert(c, pos, &ent);
    c->pin_count++;
    c->pinned_pages += npages;
    kmutex_unlock(&g_nv_mtx);
    return 1;
}

u64 PetraNvVmUnmap(u64 *a)
{
    u64 h = a[0], gpu_va = a[1], size = a[2];

    if (gpu_va & 0xFFFull) {
        return 0;
    }

    if (size > (4ull << 30)) {
        return 0;
    }

    u64 want_pages = size ? ((size + NV_GMMU_PAGE_SIZE - 1ull) / NV_GMMU_PAGE_SIZE) : 0ull;

    u64 range_end = want_pages ? (gpu_va + want_pages * NV_GMMU_PAGE_SIZE) : 0ull;
    if (want_pages && (range_end < gpu_va || range_end > NV_GMMU_VA_LIMIT)) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int unmapped_any = 0;
    int tlb_ok = 1;

    if (!want_pages) {
        /* Legacy exact-start match when size == 0 (O(log N) binary search). */
        u32 pos = nv_vmmap_lower_bound(c, gpu_va);
        if (pos < c->vmmap_count && c->vmmaps[pos].gpu_va == gpu_va) {
            int is_user = c->vmmaps[pos].is_user;
            int pin_id = c->vmmaps[pos].pin_id;
            u64 npages = c->vmmaps[pos].npages;

            nvgpu_vm_unmap(&c->vm, gpu_va, npages);

            if (c->live && nvgpu_is_live()) {
                tlb_ok = nvgpu_vm_flush_tlb(&c->vm);
                if (!tlb_ok) {
                    c->tlb_dirty = 1;
                }
            }

            nv_vmmap_erase_range(c, pos, pos + 1u);

            if (is_user && pin_id) {
                if (tlb_ok) {
                    vm_unpin(pin_id);
                } else {
                    c->quar_sticky = 1;

                    if (c->owner) {
                        c->owner->gpu_quar_pins++;
                    }

                    nv_quarantine_proc(c->owner);
                }

                if (c->pin_count) {
                    c->pin_count--;
                }

                if (c->pinned_pages >= npages) {
                    c->pinned_pages -= npages;
                } else {
                    c->pinned_pages = 0;
                }
            }

            kmutex_unlock(&g_nv_mtx);
            return tlb_ok ? 1 : 0;
        }

        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    /* Range unmap (O(log N + K)): clear all backed mappings contained in [gpu_va, range_end)
       and clear any sparse/untracked PTEs across the range, flushing TLB once. */
    int pins_to_release[64];
    u64 pin_pages[64];
    int npins = 0;
    int partial_overlap = 0;

    u32 pos = nv_vmmap_lower_bound(c, gpu_va);
    if (pos > 0) {
        u64 prev_end = c->vmmaps[pos - 1u].gpu_va + c->vmmaps[pos - 1u].npages * NV_GMMU_PAGE_SIZE;
        if (prev_end > gpu_va) {
            partial_overlap = 1;
        }
    }

    u32 rm_end = pos;
    while (rm_end < c->vmmap_count && c->vmmaps[rm_end].gpu_va < range_end) {
        u64 m0 = c->vmmaps[rm_end].gpu_va;

        u64 m1 = m0 + c->vmmaps[rm_end].npages * NV_GMMU_PAGE_SIZE;
        if (m1 > range_end) {
            partial_overlap = 1;
            break;
        }

        nvgpu_vm_unmap(&c->vm, m0, c->vmmaps[rm_end].npages);
        unmapped_any = 1;

        if (c->vmmaps[rm_end].is_user && c->vmmaps[rm_end].pin_id) {
            if (npins < 64) {
                pins_to_release[npins] = c->vmmaps[rm_end].pin_id;
                pin_pages[npins] = c->vmmaps[rm_end].npages;
                npins++;
            } else {
                /* Flush before releasing overflow pin immediately. */
                if (c->live && nvgpu_is_live() && !nvgpu_vm_flush_tlb(&c->vm)) {
                    tlb_ok = 0;
                    c->tlb_dirty = 1;
                }

                if (tlb_ok) {
                    vm_unpin(c->vmmaps[rm_end].pin_id);
                } else {
                    c->quar_sticky = 1;

                    if (c->owner) {
                        c->owner->gpu_quar_pins++;
                    }

                    nv_quarantine_proc(c->owner);
                }

                if (c->pin_count) {
                    c->pin_count--;
                }

                if (c->pinned_pages >= c->vmmaps[rm_end].npages) {
                    c->pinned_pages -= c->vmmaps[rm_end].npages;
                } else {
                    c->pinned_pages = 0;
                }
            }
        }

        rm_end++;
    }
    nv_vmmap_erase_range(c, pos, rm_end);

    if (!partial_overlap && !(gpu_va < NV_CHAN_PRIV_GVA_END && range_end > NV_CHAN_PRIV_GVA_BASE) &&
        !(gpu_va < NV_VM_RSVD_GVA_END && range_end > NV_VM_RSVD_GVA_BASE)) {
        u64 cleared = 0;
        nvgpu_vm_unmap_ex(&c->vm, gpu_va, want_pages, &cleared);

        if (cleared) {
            unmapped_any = 1;
        }
    }

    if (unmapped_any && c->live && nvgpu_is_live()) {
        if (!nvgpu_vm_flush_tlb(&c->vm)) {
            tlb_ok = 0;
            c->tlb_dirty = 1;
        }
    }

    for (int p = 0; p < npins; p++) {
        if (tlb_ok) {
            vm_unpin(pins_to_release[p]);
        } else {
            c->quar_sticky = 1;

            if (c->owner) {
                c->owner->gpu_quar_pins++;
            }

            nv_quarantine_proc(c->owner);
        }

        if (c->pin_count) {
            c->pin_count--;
        }

        if (c->pinned_pages >= pin_pages[p]) {
            c->pinned_pages -= pin_pages[p];
        } else {
            c->pinned_pages = 0;
        }
    }

    kmutex_unlock(&g_nv_mtx);
    /* Range unmap is idempotent when the range was already unmapped (e.g. by FreeVram):
       succeed as long as no partial overlap remained and TLB flush succeeded. */
    return (!partial_overlap && tlb_ok) ? 1 : 0;
}

/* ------------------------------------------- Channel & Pushbuffer Syscalls */

u64 PetraNvCreateChannel(u64 *a)
{
    u64 h = a[0];
    u32 engine_mask = (u32)a[1];

    u64 out_ch = a[2];
    if (!w32_uok(out_ch, 8, 1)) {
        return 0;
    }

    if (engine_mask & ~(u32)(PETRANV_ENGINE_COPY | PETRANV_ENGINE_2D | PETRANV_ENGINE_3D |
                             PETRANV_ENGINE_I2M | PETRANV_ENGINE_COMPUTE)) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int cslot = -1;
    for (int i = 0; i < NV_MAX_CHANS_PER_CTX; i++) {
        if (!c->chans[i].used) {
            cslot = i;
            break;
        }
    }

    if (cslot < 0) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    if (!nvgpu_chan_create(c, &c->chans[cslot], (u32)cslot, engine_mask)) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    c->chans[cslot].gen = ++c->chan_gen;
    kmutex_unlock(&g_nv_mtx);

    if (!w32_uok(out_ch, 8, 1)) {
        return 0;
    }

    *(u64 *)out_ch = (u64)(cslot + 1);
    return 1;
}

u64 PetraNvDestroyChannel(u64 *a)
{
    u64 h = a[0], ch_h = a[1];

    if (ch_h < 1 || ch_h > NV_MAX_CHANS_PER_CTX) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c || !c->chans[ch_h - 1].used || c->chans[ch_h - 1].dying) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    NvChannel *ch = &c->chans[ch_h - 1];
    ch->dying = 1; /* Prevent concurrent submits or double-destroy while draining. */
    u32 cgen = c->gen;
    u64 last_f = c->live ? ch->last_fence : 0ull;
    int drain_ok = 1;

    if (last_f) {
        u64 deadline = time_us() + 5000000ull;
        for (;;) {
            volatile u64 *fv = (volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF);
            if (*fv >= last_f) {
                break;
            }

            if (time_us() >= deadline) {
                drain_ok = 0;
                break;
            }

            kmutex_unlock(&g_nv_mtx);
            sched_sleep(&g_nv_ctxs[h - 1], 1);
            kmutex_lock(&g_nv_mtx);

            c = nv_ctx_lookup(h);
            if (!c || c->gen != cgen || !c->chans[ch_h - 1].used) {
                kmutex_unlock(&g_nv_mtx);
                return 0;
            }

            ch = &c->chans[ch_h - 1];
        }
    }

    if (ch->fence_uva) {
        vm_unmap(ch->fence_uva, 1);
        ch->fence_uva = 0;
    }

    if (drain_ok) {
        nvgpu_chan_destroy(c, ch);
    } else {
        /* Keep slot retired (used=1, dying=1, failed=1) so it cannot be reused while still live on
         * HW. */
        ch->failed = 1;
        nv_quarantine_proc(c->owner);
        kprintf("nvgpu: DestroyChannel drain timed out (chid=%u); retiring channel slot\n",
                ch->chid);
    }

    kmutex_unlock(&g_nv_mtx);
    return drain_ok ? 1 : 0;
}

u64 PetraNvSubmitPush(u64 *a)
{
    u64 h = a[0], ch_h = a[1], pushes_u = a[2];
    u32 count = (u32)a[3];
    u64 fence_out = a[4];

    if (ch_h < 1 || ch_h > NV_MAX_CHANS_PER_CTX) {
        return 0;
    }

    if (!count || count > PETRANV_MAX_PUSHES) {
        return 0;
    }

    if (!w32_uok(pushes_u, (u64)count * sizeof(PetraNvPushAbi), 0)) {
        return 0;
    }

    if (fence_out && !w32_uok(fence_out, 8, 1)) {
        return 0;
    }

    /* Copy push descriptors once before taking g_nv_mtx (no TOCTOU / no fault under mutex). */
    PetraNvPushAbi kpushes[PETRANV_MAX_PUSHES];
    memcpy(kpushes, (const void *)pushes_u, (usize)count * sizeof(PetraNvPushAbi));

    u64 seq = 0;
    int ok = 0;
    u64 wait_dl = 0;
    kmutex_lock(&g_nv_mtx);
    NvCtx *c = nv_ctx_lookup(h);
    u32 cgen = c ? c->gen : 0u;
    u32 chgen = (c && c->chans[ch_h - 1].used) ? c->chans[ch_h - 1].gen : 0u;
    while (c && c->chans[ch_h - 1].used && c->chans[ch_h - 1].gen == chgen &&
           !c->chans[ch_h - 1].dying && !c->chans[ch_h - 1].failed && c->live &&
           !nvgpu_chan_has_room(&c->chans[ch_h - 1], count)) {
        if (!wait_dl) {
            wait_dl = time_us() + 5000000ull;
        }

        if (time_us() >= wait_dl) {
            break;
        }

        kmutex_unlock(&g_nv_mtx);
        sched_sleep(&g_nv_ctxs[h - 1], 1);
        kmutex_lock(&g_nv_mtx);

        c = nv_ctx_lookup(h);
        if (!c || c->gen != cgen || !c->chans[ch_h - 1].used || c->chans[ch_h - 1].gen != chgen) {
            c = NULL;
            break;
        }
    }

    if (c && c->chans[ch_h - 1].used && c->chans[ch_h - 1].gen == chgen &&
        !c->chans[ch_h - 1].dying && !c->chans[ch_h - 1].failed) {
        ok = nvgpu_chan_submit(c, &c->chans[ch_h - 1], kpushes, count, &seq);
    }

    kmutex_unlock(&g_nv_mtx);

    if (!ok) {
        return 0;
    }

    if (fence_out) {
        if (!w32_uok(fence_out, 8, 1)) {
            return 0;
        }

        *(u64 *)fence_out = seq;
    }

    return 1;
}

u64 PetraNvWaitFence(u64 *a)
{
    u64 h = a[0], ch_h = a[1], fence = a[2];
    u32 timeout_ms = (u32)a[3];

    if (ch_h < 1 || ch_h > NV_MAX_CHANS_PER_CTX) {
        return 0;
    }

    /* Snapshot fence page pointer safely under lock; wait without holding g_nv_mtx. */
    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c || !c->chans[ch_h - 1].used) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    NvChannel *ch = &c->chans[ch_h - 1];
    u32 cgen = c->gen;
    u32 chgen = ch->gen;

    if (!fence) {
        kmutex_unlock(&g_nv_mtx);
        return 1;
    }

    if (fence > ch->last_fence) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    volatile u64 *fval = (volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF);
    if (*fval >= fence) {
        kmutex_unlock(&g_nv_mtx);
        return 1;
    }

    if (ch->failed || !timeout_ms) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    kmutex_unlock(&g_nv_mtx);

    if (timeout_ms > 30000u) {
        timeout_ms = 30000u;
    }

    u64 deadline = time_us() + (u64)timeout_ms * 1000ull;
    for (;;) {
        kmutex_lock(&g_nv_mtx);

        NvCtx *c2 = nv_ctx_lookup(h);
        if (!c2 || c2->gen != cgen || !c2->chans[ch_h - 1].used ||
            c2->chans[ch_h - 1].gen != chgen || c2->chans[ch_h - 1].failed) {
            kmutex_unlock(&g_nv_mtx);
            return 0;
        }

        volatile u64 *fv =
            (volatile u64 *)((u8 *)c2->chans[ch_h - 1].fence_cpu + PETRANV_FENCE_VALUE_OFF);

        int done = (*fv >= fence);
        if (!done && time_us() >= deadline) {
            if (timeout_ms >= 1000u) {
                NvChannel *ch2 = &c2->chans[ch_h - 1];
                u32 gp_get =
                    ch2->userd_cpu ? (ch2->userd_cpu[NV_USERD_GPGET_DW] & NV_GPFIFO_MASK) : 0u;
                kprintf("nvgpu: PetraNvWaitFence timeout ch=%u tok=0x%x want=%llu got=%llu "
                        "GPGet=%u GPPut=%u\n",
                        ch2->chid, ch2->doorbell_token, fence, *fv, gp_get, ch2->gp_put);
            }

            kmutex_unlock(&g_nv_mtx);

            if (timeout_ms >= 1000u) {
                nvgpu_gsp_poll_events();
            }

            return 0;
        }

        kmutex_unlock(&g_nv_mtx);

        if (done) {
            return 1;
        }

        sched_sleep(&g_nv_ctxs[h - 1], 1);
    }
}

u64 PetraNvMapFence(u64 *a)
{
    u64 h = a[0], ch_h = a[1], out_va = a[2];

    if (ch_h < 1 || ch_h > NV_MAX_CHANS_PER_CTX || !w32_uok(out_va, 8, 1)) {
        return 0;
    }

    u64 uva = 0;
    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (c && c->chans[ch_h - 1].used && c->chans[ch_h - 1].fence_pa) {
        NvChannel *ch = &c->chans[ch_h - 1];
        if (ch->fence_uva) {
            uva = ch->fence_uva;
        } else {
            u64 page_idx =
                NV_FENCE_AREA_BASE_PAGES + (h - 1ull) * (u64)NV_MAX_CHANS_PER_CTX + (ch_h - 1ull);
            if (!IS_WOW64 || (page_idx + 1ull) * PAGE_SIZE <= 0x100000ull) {
                u64 cand = GPU_FENCE_AREA + page_idx * PAGE_SIZE;
                if (vm_map_phys(cand, ch->fence_pa, 1, PTE_NX | VM_CACHE_WB)) {
                    ch->fence_uva = cand;
                    uva = cand;
                }
            }
        }
    }

    kmutex_unlock(&g_nv_mtx);

    if (!uva || !w32_uok(out_va, 8, 1)) {
        return 0;
    }

    *(u64 *)out_va = IS_WOW64 ? (u64)(u32)uva : uva;
    return 1;
}

u64 PetraNvQueryFault(u64 *a)
{
    u64 h = a[0], out_u = a[1];
    int clear = (a[2] != 0);

    if (!w32_uok(out_u, sizeof(PetraNvFaultAbi), 1)) {
        return 0;
    }

    PetraNvFaultAbi flt;
    kmutex_lock(&g_nv_mtx);

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    flt = c->last_fault;

    if (clear) {
        memset(&c->last_fault, 0, sizeof c->last_fault);
    }

    kmutex_unlock(&g_nv_mtx);

    if (!w32_uok(out_u, sizeof(PetraNvFaultAbi), 1)) {
        return 0;
    }

    memcpy((void *)out_u, &flt, sizeof flt);
    return 1;
}

u64 PetraNvPresentWindow(u64 *a)
{
    u64 h = a[0], desc_u = a[1];

    if (!w32_uok(desc_u, sizeof(PetraNvPresentAbi), 0)) {
        return 0;
    }

    PetraNvPresentAbi d;
    memcpy(&d, (const void *)desc_u, sizeof d);

    if (d.size < sizeof(PetraNvPresentAbi)) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);
    Window *wm = NULL;
    i32 ox = 0, oy = 0;
    Rect clip;

    if (!gui32_hwnd_target(d.hwnd, &wm, &ox, &oy, &clip) || !wm) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    NvCtx *c = nv_ctx_lookup(h);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int is_fullscreen = (ox == 0 && oy == 0 && !(wm->flags & WF_DECOR) && wm->r.x0 == 0 &&
                         wm->r.y0 == 0 && wm->r.x1 == g_scr_w && wm->r.y1 == g_scr_h);

    if (d.flags & PETRANV_PRESENT_QUERY) {
        /* Prefer zero-copy VRAM WSI for ALL windows whenever the NVIDIA GPU
           desktop compositor is active; otherwise allow fullscreen GOP flip. */
        int active =
            (c->live && (nvgpu_comp_is_active() || (nvgpu_disp_is_active() && is_fullscreen))) ? 1
                                                                                               : 0;
        kmutex_unlock(&g_nv_mtx);
        return (u64)active;
    }

    if (!c->live || !d.width || !d.height || d.width > 4096u || d.height > 4096u ||
        (d.pitch_bytes & 3u) || d.pitch_bytes < d.width * 4u || d.pitch_bytes > 4096u * 4u ||
        d.format > PETRANV_FMT_RGBA) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    u64 bytes = (u64)d.height * (u64)d.pitch_bytes;
    if (d.vram_off + bytes < d.vram_off) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    int owned = 0, vis = 0;
    for (int i = 0; i < NV_MAX_CTX_VRAM; i++) {
        if (c->vrams[i].used && d.vram_off >= c->vrams[i].vram_off &&
            d.vram_off + bytes <= c->vrams[i].vram_off + c->vrams[i].size) {
            owned = 1;
            vis = c->vrams[i].visible;
            c->vrams[i].presented = 1;
            break;
        }
    }

    if (!owned) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    /* Fast path 1: Zero-copy VRAM presentation through the NVIDIA GPU desktop compositor
       (works for both windowed and fullscreen apps, any 4B-aligned pitch, visible or high VRAM). */
    if (nvgpu_comp_is_active()) {
        u64 wsi_gva = nvgpu_comp_map_wsi(c, d.vram_off, bytes);
        if (wsi_gva) {
            int swap_rb = (d.format == PETRANV_FMT_RGBA) ? 1 : 0;
            int vsync = (d.flags & PETRANV_PRESENT_VSYNC) != 0;
            kmutex_unlock(&g_nv_mtx);

            /* nvgpu_comp_map_wsi can sleep: the window may be gone or have moved. */
            if (!gui32_hwnd_target(d.hwnd, &wm, &ox, &oy, &clip) || !wm) {
                return 0;
            }

            return wm_gpu_present(wm, c, d.vram_off, wsi_gva, ox, oy, (i32)d.width, (i32)d.height,
                                  d.pitch_bytes / 4u, swap_rb, 0, 0ull, vsync)
                       ? 1
                       : 0;
        }
    }

    /* Fast path 2: Direct NVDisplay flip when fullscreen and GPU compositor is off. */
    if (vis && nvgpu_disp_is_active() && is_fullscreen && (i32)d.width == g_scr_w &&
        (i32)d.height == g_scr_h) {
        int flipped = nvgpu_disp_flip(d.vram_off, d.width, d.height, d.pitch_bytes,
                                      (d.flags & PETRANV_PRESENT_VSYNC) != 0);
        kmutex_unlock(&g_nv_mtx);
        return flipped ? 1 : 0;
    }

    if (vis && g_nv_bar1 && nv_span_ok(d.vram_off, bytes, g_nv_bar1_map_size)) {
        if (!gui32_hwnd_target(d.hwnd, &wm, &ox, &oy, &clip) || !wm || !wm->surf.px) {
            kmutex_unlock(&g_nv_mtx);
            return 0;
        }

        Rect cr = wm_client_rect(wm);
        i32 dx = (cr.x0 - wm->r.x0) + ox;

        i32 dy = (cr.y0 - wm->r.y0) + oy;
        if (dx < 0 || dy < 0 || dx >= wm->surf.w || dy >= wm->surf.h) {
            kmutex_unlock(&g_nv_mtx);
            return 0;
        }

        i32 max_w = (cr.x1 - wm->r.x0) - dx;
        i32 max_h = (cr.y1 - wm->r.y0) - dy;

        if (clip.x1 > ox && clip.x1 - ox < max_w) {
            max_w = clip.x1 - ox;
        }

        if (clip.y1 > oy && clip.y1 - oy < max_h) {
            max_h = clip.y1 - oy;
        }

        if (dx + max_w > wm->surf.w) {
            max_w = wm->surf.w - dx;
        }

        if (dy + max_h > wm->surf.h) {
            max_h = wm->surf.h - dy;
        }

        if (max_w <= 0 || max_h <= 0) {
            kmutex_unlock(&g_nv_mtx);
            return 0;
        }

        u32 copy_w = ((i32)d.width < max_w) ? d.width : (u32)max_w;
        u32 copy_h = ((i32)d.height < max_h) ? d.height : (u32)max_h;
        nv_fb_flush();
        int swap_rb = (d.format == PETRANV_FMT_RGBA);
        for (u32 y = 0; y < copy_h; y++) {
            const u32 *src = (const u32 *)(g_nv_bar1 + d.vram_off + (u64)y * d.pitch_bytes);
            u32 *dst = wm->surf.px + (usize)(dy + (i32)y) * (usize)wm->surf.pitch + (usize)dx;

            if (!swap_rb) {
                memcpy(dst, src, (usize)copy_w * 4u);
            } else {
                for (u32 x = 0; x < copy_w; x++) {
                    u32 p = src[x];
                    dst[x] = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
                }
            }
        }
        wm_damage_all(wm);
        kmutex_unlock(&g_nv_mtx);
        return 1;
    }

    kmutex_unlock(&g_nv_mtx);
    return 0;
}

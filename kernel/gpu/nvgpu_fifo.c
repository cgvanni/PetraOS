/* nvgpu_fifo.c -- NVIDIA GA102 GPFIFO channels (AMPERE_CHANNEL_GPFIFO_A 0xC56F),
 * subchannel engine objects, semaphore-release fence packets, USERD GPPut/GPGet,
 * NV_USERMODE_DOORBELL submission, and AMPERE_DMA_COPY_B (0xC7B5) pushbuilder.
 */
#include "nvgpu_int.h"

/* Reserved kernel-private GPU VA window at top of 40-bit GPFIFO VA space
 * [0x000000FF00000000 .. 0x0000010000000000), strictly below NV_GPFIFO_VA_LIMIT (1<<40). */
#define NV_CHAN_PRIV_GVA_STRIDE 0x0000000000100000ull /* 1 MB per channel slot */
#define NV_CHAN_GPFIFO_GVA(slot) \
    (NV_CHAN_PRIV_GVA_BASE + (u64)(slot) * NV_CHAN_PRIV_GVA_STRIDE + 0x00000ull)
#define NV_CHAN_SEMPUSH_GVA(slot) \
    (NV_CHAN_PRIV_GVA_BASE + (u64)(slot) * NV_CHAN_PRIV_GVA_STRIDE + 0x10000ull)
#define NV_CHAN_FENCE_GVA(slot) \
    (NV_CHAN_PRIV_GVA_BASE + (u64)(slot) * NV_CHAN_PRIV_GVA_STRIDE + 0x20000ull)
#define NV_SCRUB_CHUNK_BYTES (64ull << 20) /* 64 MB per DMA fill */

/* GSP-RM 535.113.01 NV_MEMORY_DESC_PARAMS */
typedef struct NvRmMemDesc {
    u64 base;
    u64 size;
    u32 address_space; /* 1 = SYSMEM, 2 = VIDMEM */
    u32 cache_attrib;  /* 0 = CACHED, 1 = UNCACHED */
} NvRmMemDesc;

/* GSP-RM 535.113.01 NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS (alloc_channel.h) */
typedef struct NvRmChanGpfifoParams {
    u32 h_object_error;
    u32 h_object_buffer;
    u64 gp_fifo_offset;
    u32 gp_fifo_entries;
    u32 flags;
    u32 h_context_share;
    u32 h_va_space;
    u32 h_userd_memory[8];
    u64 userd_offset[8];
    u32 engine_type;
    u32 cid;
    u32 sub_device_id;
    u32 h_object_ecc_error;
    NvRmMemDesc instance_mem;
    NvRmMemDesc userd_mem;
    NvRmMemDesc ramfc_mem;
    NvRmMemDesc mthdbuf_mem;
    u32 h_phys_channel_group;
    u32 internal_flags;
    NvRmMemDesc error_notifier_mem;
    NvRmMemDesc ecc_error_notifier_mem;
    u32 process_id;
    u32 sub_process_id;
    u32 encrypt_iv[3];
    u32 decrypt_iv[3];
    u32 hmac_nonce[8];
} NvRmChanGpfifoParams;

typedef struct NvRmCtrlBindParams {
    u32 engine_type;
} NvRmCtrlBindParams;

typedef struct NvRmCtrlScheduleParams {
    u8 b_enable;
    u8 b_skip_submit;
} NvRmCtrlScheduleParams;

typedef char nv_sched_params_size_assert[(sizeof(NvRmCtrlScheduleParams) == 2) ? 1 : -1];

typedef struct NvRmCtrlSubmitTokenParams {
    u32 work_submit_token;
} NvRmCtrlSubmitTokenParams;

typedef struct NvRmCeAllocParams {
    u32 version;
    u32 engine_type;
} NvRmCeAllocParams;

/* NV_KERNELCHANNEL_ALLOC_INTERNALFLAGS_* (535.113.01) */
#define NV_KCHAN_INTFLAGS_USER_NONE 0x14u /* PRIV_USER | ERR_NONE | ECC_NONE */

static u32 nv_alloc_rm_handle(void)
{
    if (!g_nv_gsp.next_handle) {
        g_nv_gsp.next_handle = 0xBEEF0010u;
    }

    return g_nv_gsp.next_handle++;
}

static int nv_alloc_userd_page(void)
{
    /* Page 255 is reserved for the golden GR context channel (nvgpu_gr.c). */
    for (u32 i = 0; i < 255u; i++) {
        u32 w = i >> 5, b = 1u << (i & 31u);
        if (!(g_nv_gsp.userd_page_bmp[w] & b)) {
            g_nv_gsp.userd_page_bmp[w] |= b;
            return (int)i;
        }
    }
    return -1;
}

static void nv_free_userd_page(u32 page)
{
    if (page < 256u) {
        g_nv_gsp.userd_page_bmp[page >> 5] &= ~(1u << (page & 31u));
    }
}

static void nv_chan_write_gp(NvChannel *ch, u64 gva, u32 dw_count, u32 flags)
{
    u32 idx = ch->gp_put & NV_GPFIFO_MASK;
    u32 e0 = (u32)(gva & NV_GP_ENTRY0_ADDR_MASK);
    u32 e1 = (u32)((gva >> 32) & NV_GP_ENTRY1_GET_HI_MASK);
    e1 |= ((dw_count & NVC56F_GP_ENTRY1_LENGTH_MASK) << NV_GP_ENTRY1_LEN_SHIFT);

    if (flags & (PETRANV_PUSH_NO_PREFETCH | PETRANV_PUSH_SYNC)) {
        e1 |= NV_GP_ENTRY1_NO_PREFETCH;
    }

    ch->gpfifo_cpu[idx] = ((u64)e1 << 32) | (u64)e0;
    ch->gp_put = (ch->gp_put + 1u) & NV_GPFIFO_MASK;
}

/* Build a 6-dword AMPERE_CHANNEL_GPFIFO_A (0xC56F) 64-bit semaphore release
 * pushbuffer targeting sem_gva with payload fence_val (host-coherent WFI). */
void nvgpu_build_sem_release_push(u32 *out_dw, u64 sem_gva, u64 fence_val)
{
    if (!out_dw) {
        return;
    }

    out_dw[0] = NV_MTHD_INCR(0u, NVC56F_SEM_ADDR_LO, 5u);
    out_dw[1] = (u32)(sem_gva & 0xFFFFFFFFull);
    out_dw[2] = (u32)(sem_gva >> 32);
    out_dw[3] = (u32)(fence_val & 0xFFFFFFFFull);
    out_dw[4] = (u32)(fence_val >> 32);
    out_dw[5] = NVC56F_SEM_EXEC_RELEASE_WFI;
}

/* Build an AMPERE_DMA_COPY_B (0xC7B5) linear copy pushbuffer on subchannel 4.
 * Returns number of 32-bit dwords written (11 dwords). */
u32 nvgpu_build_dma_copy_push(u32 *out_dw, u64 src_va, u64 dst_va, u32 bytes)
{
    if (!out_dw || !bytes) {
        return 0;
    }

    out_dw[0] = NV_MTHD_INCR(NVC7B5_SUBCH, NVC7B5_OFFSET_IN_UPPER, 8u);
    out_dw[1] = (u32)(src_va >> 32);
    out_dw[2] = (u32)(src_va & 0xFFFFFFFFull);
    out_dw[3] = (u32)(dst_va >> 32);
    out_dw[4] = (u32)(dst_va & 0xFFFFFFFFull);
    out_dw[5] = bytes;
    out_dw[6] = bytes;
    out_dw[7] = bytes;
    out_dw[8] = 1u;
    out_dw[9] = NV_MTHD_INCR(NVC7B5_SUBCH, NVC7B5_LAUNCH_DMA, 1u);
    out_dw[10] = NVC7B5_LAUNCH_DMA_LINEAR;
    return 11u;
}

/* Build an AMPERE_DMA_COPY_B (0xC7B5) constant-32-bit fill pushbuffer on subchannel 4.
 * dst_va and bytes must be 4 KB page-aligned (max 64 MB per call = 16384 lines x 4096 B).
 * Returns number of 32-bit dwords written (15 dwords). */
u32 nvgpu_build_dma_fill_push(u32 *out_dw, u64 dst_va, u64 bytes, u32 fill_val)
{
    if (!out_dw || !bytes || (bytes & 0xFFFull) || bytes > NV_SCRUB_CHUNK_BYTES) {
        return 0;
    }

    u32 lines = (u32)(bytes >> 12); /* 4096 B = 1024 x 4-byte components per line */
    u32 launch = NVC7B5_LAUNCH_DMA_FILL_CONST | (lines > 1u ? NVC7B5_LAUNCH_DMA_MULTI_LINE : 0u);
    out_dw[0] = NV_MTHD_INCR(NVC7B5_SUBCH, NVC56F_SET_OBJECT, 1u);
    out_dw[1] = NV_CLS_DMA_COPY_B;
    out_dw[2] = NV_MTHD_INCR(NVC7B5_SUBCH, NVC7B5_SET_REMAP_CONST_A, 1u);
    out_dw[3] = fill_val;
    out_dw[4] = NV_MTHD_INCR(NVC7B5_SUBCH, NVC7B5_SET_REMAP_COMPONENTS, 1u);
    out_dw[5] = NVC7B5_REMAP_CONST_A_4B;
    out_dw[6] = NV_MTHD_INCR(NVC7B5_SUBCH, NVC7B5_OFFSET_OUT_UPPER, 6u);
    out_dw[7] = (u32)(dst_va >> 32);
    out_dw[8] = (u32)(dst_va & 0xFFFFFFFFull);
    out_dw[9] = 4096u;  /* PITCH_IN */
    out_dw[10] = 4096u; /* PITCH_OUT */
    out_dw[11] = 1024u; /* LINE_LENGTH_IN (1024 x 4 B = 4096 B) */
    out_dw[12] = lines; /* LINE_COUNT (1..16384) */
    out_dw[13] = NV_MTHD_INCR(NVC7B5_SUBCH, NVC7B5_LAUNCH_DMA, 1u);
    out_dw[14] = launch;
    return 15u;
}

static int nv_chan_map_priv_pages(NvCtx *c, NvChannel *ch, u32 slot)
{
    u64 gp_pages[NV_GPFIFO_PAGES];
    u64 sem_pages[NV_SEM_PUSH_PAGES];
    for (u32 i = 0; i < NV_GPFIFO_PAGES; i++) {
        gp_pages[i] = ch->gpfifo_pa + (u64)i * PAGE_SIZE;
    }
    for (u32 i = 0; i < NV_SEM_PUSH_PAGES; i++) {
        sem_pages[i] = ch->sem_push_pa + (u64)i * PAGE_SIZE;
    }

    ch->gpfifo_gva = NV_CHAN_GPFIFO_GVA(slot);
    ch->sem_push_gva = NV_CHAN_SEMPUSH_GVA(slot);
    ch->fence_gva = NV_CHAN_FENCE_GVA(slot);

    u32 ro_coh = PETRANV_VM_COHERENT | PETRANV_VM_VOLATILE;
    u32 rw_coh = PETRANV_VM_WRITE | PETRANV_VM_COHERENT | PETRANV_VM_VOLATILE;

    if (!nvgpu_vm_map_sysmem(&c->vm, ch->gpfifo_gva, gp_pages, NV_GPFIFO_PAGES, 0, ro_coh)) {
        return 0;
    }

    if (!nvgpu_vm_map_sysmem(&c->vm, ch->sem_push_gva, sem_pages, NV_SEM_PUSH_PAGES, 0, ro_coh)) {
        nvgpu_vm_unmap(&c->vm, ch->gpfifo_gva, NV_GPFIFO_PAGES);
        return 0;
    }

    if (!nvgpu_vm_map_sysmem(&c->vm, ch->fence_gva, &ch->fence_pa, 1, 0, rw_coh)) {
        nvgpu_vm_unmap(&c->vm, ch->sem_push_gva, NV_SEM_PUSH_PAGES);
        nvgpu_vm_unmap(&c->vm, ch->gpfifo_gva, NV_GPFIFO_PAGES);
        return 0;
    }

    return 1;
}

static void nv_chan_unmap_priv_pages(NvCtx *c, NvChannel *ch)
{
    if (ch->gpfifo_gva) {
        nvgpu_vm_unmap(&c->vm, ch->gpfifo_gva, NV_GPFIFO_PAGES);
    }

    if (ch->sem_push_gva) {
        nvgpu_vm_unmap(&c->vm, ch->sem_push_gva, NV_SEM_PUSH_PAGES);
    }

    if (ch->fence_gva) {
        nvgpu_vm_unmap(&c->vm, ch->fence_gva, 1);
    }
}

int nvgpu_chan_create(NvCtx *c, NvChannel *ch, u32 slot, u32 engine_mask)
{
    if (!c || !ch || slot >= NV_MAX_CHANS_PER_CTX) {
        return 0;
    }

    memset(ch, 0, sizeof *ch);

    int live = (c->live && nvgpu_is_live());
    u32 eff_mask = engine_mask ? engine_mask
                               : (PETRANV_ENGINE_3D | PETRANV_ENGINE_COMPUTE | PETRANV_ENGINE_COPY);
    u32 eng_type = (eff_mask == PETRANV_ENGINE_COPY) ? NV_ENG_TYPE_COPY0 : NV_ENG_TYPE_GR0;

    if (live) {
        nvgpu_fifo_discover_engines();

        if (eff_mask == PETRANV_ENGINE_COPY) {
            eng_type = g_nv_gsp.async_ce_engine ? g_nv_gsp.async_ce_engine : NV_ENG_TYPE_COPY0;
        }

        if (eng_type == NV_ENG_TYPE_GR0 && !nvgpu_gr_init_golden()) {
            return 0;
        }

        ch->mthdbuf_size = nvgpu_fifo_query_mthdbuf_size();
        ch->mthdbuf_pages = ((u64)ch->mthdbuf_size + PAGE_SIZE - 1ull) / PAGE_SIZE;
    } else {
        ch->mthdbuf_pages = 8;
        ch->mthdbuf_size = (u32)(ch->mthdbuf_pages * PAGE_SIZE);
    }

    ch->gpfifo_cpu = (u64 *)dma_alloc(NV_GPFIFO_PAGES, 1, DMA_HIGH | DMA_ZERO, &ch->gpfifo_pa);
    ch->sem_push_cpu =
        (u32 *)dma_alloc(NV_SEM_PUSH_PAGES, 1, DMA_HIGH | DMA_ZERO, &ch->sem_push_pa);
    ch->fence_cpu = (u64 *)dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &ch->fence_pa);
    ch->mthdbuf_cpu = (u8 *)dma_alloc(ch->mthdbuf_pages, 1, DMA_HIGH | DMA_ZERO, &ch->mthdbuf_pa);

    if (live && g_nv_vram_vis && g_nv_bar1) {
        u64 inst_off = nv_vram_alloc_blk(g_nv_vram_vis, PAGE_SIZE, PAGE_SIZE);

        u64 userd_off =
            (inst_off != ~0ull) ? nv_vram_alloc_blk(g_nv_vram_vis, PAGE_SIZE, PAGE_SIZE) : ~0ull;
        if (inst_off == ~0ull || userd_off == ~0ull ||
            !nv_span_ok(inst_off, PAGE_SIZE, g_nv_bar1_map_size) ||
            !nv_span_ok(userd_off, PAGE_SIZE, g_nv_bar1_map_size)) {
            if (inst_off != ~0ull) {
                nv_vram_free_blk(g_nv_vram_vis, inst_off);
            }

            if (userd_off != ~0ull) {
                nv_vram_free_blk(g_nv_vram_vis, userd_off);
            }

            goto fail;
        }

        ch->inst_in_vram = 1;
        ch->inst_pa = inst_off;
        ch->inst_cpu = (u64 *)(g_nv_bar1 + inst_off);
        ch->userd_pa = userd_off;
        ch->userd_cpu = (u32 *)(g_nv_bar1 + userd_off);
        memset(ch->inst_cpu, 0, PAGE_SIZE);
        memset(ch->userd_cpu, 0, PAGE_SIZE);
    } else {
        ch->userd_cpu = (u32 *)dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &ch->userd_pa);
        ch->inst_cpu = (u64 *)dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &ch->inst_pa);
    }

    if (!ch->gpfifo_cpu || !ch->userd_cpu || !ch->inst_cpu || !ch->sem_push_cpu || !ch->fence_cpu ||
        !ch->mthdbuf_cpu) {
        goto fail;
    }

    /* Bind context's 5-level GA102 GMMU PDB into channel instance block (0x200). */
    u64 pdb_aper = c->vm.pd3_in_vram ? NV_RAMIN_PAGE_DIR_BASE_TARGET_VID_MEM
                                     : NV_RAMIN_PAGE_DIR_BASE_TARGET_SYS_MEM_COHERENT;
    ch->inst_cpu[NV_INST_PDB_LO_QW] = (c->vm.pd3.pa & ~0xFFFull) | pdb_aper |
                                      NV_RAMIN_PAGE_DIR_BASE_VOL_TRUE |
                                      NV_RAMIN_USE_NEW_PT_FORMAT_TRUE | NV_RAMIN_BIG_PAGE_SIZE_64KB;
    ch->inst_cpu[NV_INST_PDB_LIMIT_QW] = NV_GMMU_VA_LIMIT - 1ull;
    _mm_sfence();

    if (ch->inst_in_vram) {
        nv_fb_flush();
    }

    if (!nv_chan_map_priv_pages(c, ch, slot)) {
        goto fail;
    }

    int is_async_ce = (eff_mask == PETRANV_ENGINE_COPY);

    int upage = live ? nv_alloc_userd_page() : (int)slot;
    if (upage < 0) {
        goto fail_unmap;
    }

    u32 userd_page = (u32)upage;
    /* On GA102 GSP-RM, USERD_PAGE_FIXED assigns hardware CHID = (userd_page << 3) | userd_i.
       Using userd_i = 0 keeps USERD at byte offset 0 of each channel's dedicated 4 KB page
       while giving every concurrent channel a collision-free hardware CHID in [0..2040]. */
    ch->chid = live ? (userd_page << 3) : slot;
    ch->runlist_id =
        is_async_ce ? (live ? g_nv_gsp.async_ce_runlist : 1u) : (live ? g_nv_gsp.gr_runlist : 0u);
    u32 db_id =
        is_async_ce ? (live ? g_nv_gsp.async_ce_doorbell : 1u) : (live ? g_nv_gsp.gr_doorbell : 0u);
    ch->engine_mask = eff_mask;
    ch->doorbell_token = (db_id << 16) | (ch->chid & 0xFFFFu);

    /* When GSP-RM is live, register the GPFIFO channel and engine subchannels via RPC. */
    if (live) {
        if (!nvgpu_vm_flush_tlb(&c->vm)) {
            nv_free_userd_page(userd_page);
            goto fail_unmap;
        }

        u32 h_chan = nv_alloc_rm_handle();

        NvRmChanGpfifoParams *params = (NvRmChanGpfifoParams *)pages_alloc(1, 1);
        if (!params) {
            nv_free_userd_page(userd_page);
            goto fail_unmap;
        }

        params->gp_fifo_offset = ch->gpfifo_gva;
        params->gp_fifo_entries = NV_GPFIFO_ENTRIES;
        params->flags =
            ((userd_page & NVOS04_FLAGS_USERD_PAGE_MASK) << NVOS04_FLAGS_USERD_PAGE_SHIFT) |
            NVOS04_FLAGS_USERD_PAGE_FIXED;
        params->internal_flags = NV_KCHAN_INTFLAGS_USER_NONE;
        params->h_va_space = c->vm.rm_vaspace_handle;
        params->engine_type = eng_type;
        params->cid = ch->chid;
        params->instance_mem.base = ch->inst_pa;
        params->instance_mem.size = PAGE_SIZE;
        params->instance_mem.address_space = ch->inst_in_vram ? ADDR_FBMEM : ADDR_SYSMEM;
        params->instance_mem.cache_attrib =
            ch->inst_in_vram ? NV_MEMORY_UNCACHED : NV_MEMORY_CACHED;
        params->userd_mem.base = ch->userd_pa;
        params->userd_mem.size = 0x200u;
        params->userd_mem.address_space = ch->inst_in_vram ? ADDR_FBMEM : ADDR_SYSMEM;
        params->userd_mem.cache_attrib = ch->inst_in_vram ? NV_MEMORY_UNCACHED : NV_MEMORY_CACHED;
        params->ramfc_mem.base = ch->inst_pa;
        params->ramfc_mem.size = NV_RAMFC_SIZE_VAL;
        params->ramfc_mem.address_space = ch->inst_in_vram ? ADDR_FBMEM : ADDR_SYSMEM;
        params->ramfc_mem.cache_attrib = ch->inst_in_vram ? NV_MEMORY_UNCACHED : NV_MEMORY_CACHED;
        params->mthdbuf_mem.base = ch->mthdbuf_pa;
        params->mthdbuf_mem.size = ch->mthdbuf_size;
        params->mthdbuf_mem.address_space = ADDR_SYSMEM;
        params->mthdbuf_mem.cache_attrib = NV_MEMORY_CACHED;

        int alloc_ok = nvgpu_gsp_rm_alloc_io(c->rm_client, c->rm_device, h_chan, NV_CLS_GPFIFO_A,
                                             params, (u32)sizeof *params);
        pages_free(params, 1);

        if (!alloc_ok) {
            kprintf("nvgpu: GSP-RM GPFIFO channel alloc failed (chid=%u eng=%u)\n", ch->chid,
                    eng_type);
            nv_free_userd_page(userd_page);
            goto fail_unmap;
        }

        ch->rm_chan_handle = h_chan;

        NvRmCtrlBindParams bind;
        bind.engine_type = eng_type;

        if (!nvgpu_gsp_rm_ctrl(c->rm_client, h_chan, NVA06F_CTRL_CMD_BIND, &bind,
                               (u32)sizeof bind)) {
            kprintf("nvgpu: GSP-RM GPFIFO bind failed (chid=%u)\n", ch->chid);
            nvgpu_chan_destroy(c, ch);
            return 0;
        }

        NvRmCtrlScheduleParams sched;
        memset(&sched, 0, sizeof sched);
        sched.b_enable = 1;

        if (!nvgpu_gsp_rm_ctrl(c->rm_client, h_chan, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &sched,
                               (u32)sizeof sched)) {
            kprintf("nvgpu: GSP-RM GPFIFO schedule failed (chid=%u)\n", ch->chid);
            nvgpu_chan_destroy(c, ch);
            return 0;
        }

        /* Promote GR context buffers before allocating 3D/Compute/I2M/2D engine classes. */
        if (eng_type == NV_ENG_TYPE_GR0) {
            if (!nvgpu_gr_promote_channel(c, ch, slot)) {
                kprintf("nvgpu: GR channel promote failed (chid=%u)\n", ch->chid);
                nvgpu_chan_destroy(c, ch);
                return 0;
            }
        }

        /* Allocate requested hardware subchannel classes on this channel. */
        static const struct {
            u32 bit;
            u32 cls;
        } k_subch[5] = {
            {PETRANV_ENGINE_3D, NV_CLS_AMPERE_B},     {PETRANV_ENGINE_COMPUTE, NV_CLS_COMPUTE_B},
            {PETRANV_ENGINE_I2M, NV_CLS_I2M_B},       {PETRANV_ENGINE_2D, NV_CLS_TWOD_A},
            {PETRANV_ENGINE_COPY, NV_CLS_DMA_COPY_B},
        };
        for (int i = 0; i < 5; i++) {
            if (!(ch->engine_mask & k_subch[i].bit)) {
                continue;
            }

            u32 h_obj = nv_alloc_rm_handle();
            int sub_ok;

            if (k_subch[i].cls == NV_CLS_DMA_COPY_B) {
                NvRmCeAllocParams cep;
                cep.version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1;
                cep.engine_type =
                    (eng_type == NV_ENG_TYPE_GR0)
                        ? (g_nv_gsp.gr_ce_engine ? g_nv_gsp.gr_ce_engine : NV_ENG_TYPE_COPY0)
                        : eng_type;
                sub_ok = nvgpu_gsp_rm_alloc(c->rm_client, h_chan, h_obj, NV_CLS_DMA_COPY_B, &cep,
                                            (u32)sizeof cep);
            } else {
                sub_ok = nvgpu_gsp_rm_alloc(c->rm_client, h_chan, h_obj, k_subch[i].cls, NULL, 0);
            }

            if (!sub_ok) {
                kprintf("nvgpu: GSP-RM subchannel class 0x%x alloc failed (chid=%u)\n",
                        k_subch[i].cls, ch->chid);
                nvgpu_chan_destroy(c, ch);
                return 0;
            }

            ch->rm_obj_handles[i] = h_obj;
        }

        /* Query GSP-RM submit token; on GA102 GSP-RM 535.113.01 may return 0 when the
           host computes (doorbell_id << 16) | chid directly from the runlist config. */
        u32 hw_tok = (db_id << 16) | (ch->chid & 0xFFFFu);
        NvRmCtrlSubmitTokenParams tok;
        tok.work_submit_token = 0xFFFFFFFFu;

        if (!nvgpu_gsp_rm_ctrl(c->rm_client, h_chan, NVC36F_CTRL_CMD_GPFIFO_GET_SUBMIT_TOKEN, &tok,
                               (u32)sizeof tok)) {
            kprintf("nvgpu: GSP-RM submit token query failed (chid=%u)\n", ch->chid);
            nvgpu_chan_destroy(c, ch);
            return 0;
        }

        ch->doorbell_token = (tok.work_submit_token && tok.work_submit_token != 0xFFFFFFFFu)
                                 ? tok.work_submit_token
                                 : hw_tok;
        kprintf(
            "nvgpu: chan ready chid=%u eng=%u runl=%u db=%u rm_tok=0x%x use_tok=0x%x mask=0x%x\n",
            ch->chid, eng_type, ch->runlist_id, db_id, tok.work_submit_token, ch->doorbell_token,
            ch->engine_mask);
    }

    ch->used = 1;
    return 1;

fail_unmap:
    nv_chan_unmap_priv_pages(c, ch);
fail:
    if (ch->gpfifo_cpu) {
        dma_free(ch->gpfifo_cpu, NV_GPFIFO_PAGES);
    }

    if (ch->inst_in_vram) {
        if (g_nv_vram_vis && ch->userd_cpu) {
            nv_vram_free_blk(g_nv_vram_vis, ch->userd_pa);
        }

        if (g_nv_vram_vis && ch->inst_cpu) {
            nv_vram_free_blk(g_nv_vram_vis, ch->inst_pa);
        }
    } else {
        if (ch->userd_cpu) {
            dma_free(ch->userd_cpu, 1);
        }

        if (ch->inst_cpu) {
            dma_free(ch->inst_cpu, 1);
        }
    }

    if (ch->sem_push_cpu) {
        dma_free(ch->sem_push_cpu, NV_SEM_PUSH_PAGES);
    }

    if (ch->fence_cpu) {
        dma_free(ch->fence_cpu, 1);
    }

    if (ch->mthdbuf_cpu) {
        dma_free(ch->mthdbuf_cpu, ch->mthdbuf_pages);
    }

    memset(ch, 0, sizeof *ch);
    return 0;
}

void nvgpu_chan_destroy(NvCtx *c, NvChannel *ch)
{
    if (!c || !ch) {
        return;
    }

    if (c->live && nvgpu_is_live() && ch->rm_chan_handle) {
        for (int i = 0; i < 5; i++) {
            if (ch->rm_obj_handles[i]) {
                nvgpu_gsp_rm_free(c->rm_client, ch->rm_chan_handle, ch->rm_obj_handles[i]);
                ch->rm_obj_handles[i] = 0;
            }
        }
        nvgpu_gsp_rm_free(c->rm_client, c->rm_device, ch->rm_chan_handle);
        ch->rm_chan_handle = 0;
        nv_free_userd_page(ch->chid >> 3);
    }

    /* Unmap and free per-channel GR context buffers AFTER RM channel destruction. */
    nvgpu_gr_free_channel(c, ch);

    nv_chan_unmap_priv_pages(c, ch);

    if (c->live && nvgpu_is_live()) {
        (void)nvgpu_vm_flush_tlb(&c->vm);
    }

    if (ch->gpfifo_cpu) {
        dma_free(ch->gpfifo_cpu, NV_GPFIFO_PAGES);
    }

    if (ch->inst_in_vram) {
        if (g_nv_vram_vis && ch->userd_cpu) {
            nv_vram_free_blk(g_nv_vram_vis, ch->userd_pa);
        }

        if (g_nv_vram_vis && ch->inst_cpu) {
            nv_vram_free_blk(g_nv_vram_vis, ch->inst_pa);
        }
    } else {
        if (ch->userd_cpu) {
            dma_free(ch->userd_cpu, 1);
        }

        if (ch->inst_cpu) {
            dma_free(ch->inst_cpu, 1);
        }
    }

    if (ch->sem_push_cpu) {
        dma_free(ch->sem_push_cpu, NV_SEM_PUSH_PAGES);
    }

    if (ch->fence_cpu) {
        dma_free(ch->fence_cpu, 1);
    }

    if (ch->mthdbuf_cpu) {
        dma_free(ch->mthdbuf_cpu, ch->mthdbuf_pages);
    }

    memset(ch, 0, sizeof *ch);
}

int nvgpu_chan_has_room(const NvChannel *ch, u32 count)
{
    if (!ch || !ch->used || ch->dying || ch->failed || !ch->userd_cpu || !ch->fence_cpu) {
        return 0;
    }

    u32 gp_get = ch->userd_cpu[NV_USERD_GPGET_DW] & NV_GPFIFO_MASK;

    u32 used_slots = (ch->gp_put - gp_get) & NV_GPFIFO_MASK;
    if (used_slots + count + 1u >= NV_GPFIFO_ENTRIES - 1u) {
        return 0;
    }

    u64 done_fence = *(volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF);

    /* Guard against a user pushbuffer forging a fence value beyond last_fence. */
    if (done_fence > ch->last_fence) {
        return 0;
    }

    if (ch->last_fence - done_fence >= (NV_SEM_PUSH_SLOTS - 2u)) {
        return 0;
    }

    return 1;
}

int nvgpu_chan_submit(NvCtx *c, NvChannel *ch, const PetraNvPushAbi *pushes, u32 count,
                      u64 *out_fence)
{
    if (!c || !ch || !ch->used || ch->dying || ch->failed || g_nv_quiesced || !pushes || !count ||
        count > PETRANV_MAX_PUSHES) {
        if (ch && (ch->failed || ch->dying)) {
            kprintf("nvgpu: submit reject ch=%u dying=%d failed=%d\n", ch->chid, ch->dying,
                    ch->failed);
        }

        return 0;
    }

    /* Validate every pushbuffer fits in 40-bit GPFIFO space (below kernel private window)
       and every page is mapped VALID in the context's 5-level GMMU. */
    for (u32 i = 0; i < count; i++) {
        if (!pushes[i].dw_count || pushes[i].dw_count > NVC56F_GP_ENTRY1_LENGTH_MASK ||
            (pushes[i].gpu_va & 3ull)) {
            kprintf("nvgpu: submit reject ch=%u push[%u] bad dw=%u va=0x%llx\n", ch->chid, i,
                    pushes[i].dw_count, pushes[i].gpu_va);
            return 0;
        }

        if (pushes[i].flags & ~(u32)(PETRANV_PUSH_NO_PREFETCH | PETRANV_PUSH_SYNC)) {
            kprintf("nvgpu: submit reject ch=%u push[%u] bad flags=0x%x\n", ch->chid, i,
                    pushes[i].flags);
            return 0;
        }

        u64 bytes = (u64)pushes[i].dw_count * 4ull;
        if (pushes[i].gpu_va + bytes < pushes[i].gpu_va ||
            pushes[i].gpu_va + bytes > NV_CHAN_PRIV_GVA_BASE) {
            kprintf("nvgpu: submit reject ch=%u push[%u] va OOB 0x%llx+%llu\n", ch->chid, i,
                    pushes[i].gpu_va, bytes);
            return 0;
        }

        u64 p0 = pushes[i].gpu_va & ~0xFFFull;
        u64 p1 = (pushes[i].gpu_va + bytes - 1ull) & ~0xFFFull;

        u64 bad_va = 0, bad_pte = 0;
        if (!nvgpu_vm_range_valid(&c->vm, p0, p1, &bad_va, &bad_pte)) {
            kprintf("nvgpu: submit reject ch=%u push[%u] unmapped va=0x%llx pte=0x%llx\n", ch->chid,
                    i, bad_va, bad_pte);
            return 0;
        }
    }

    /* Ensure GPFIFO ring has room AND in-flight submits never wrap our semaphore push slots. */
    if (!nvgpu_chan_has_room(ch, count)) {
        u32 gp_get = ch->userd_cpu[NV_USERD_GPGET_DW] & NV_GPFIFO_MASK;
        u32 used_slots = (ch->gp_put - gp_get) & NV_GPFIFO_MASK;
        u64 done_fence = *(volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF);
        kprintf("nvgpu: submit reject ch=%u ring full (used=%u/%u cnt=%u inflight=%llu/%u)\n",
                ch->chid, used_slots, NV_GPFIFO_ENTRIES, count, ch->last_fence - done_fence,
                NV_SEM_PUSH_SLOTS);
        return 0;
    }

    for (u32 i = 0; i < count; i++) {
        nv_chan_write_gp(ch, pushes[i].gpu_va, pushes[i].dw_count, pushes[i].flags);
    }

    /* Append kernel-owned 64-bit semaphore release into a slot inside sem_push_cpu
       (512 slots x 64 bytes = 32 KB -> guaranteed no overwrite while in flight). */
    u64 seq = ++ch->last_fence;
    u32 sem_slot = (u32)(seq & (NV_SEM_PUSH_SLOTS - 1u));
    u32 *sem_dst = ch->sem_push_cpu + sem_slot * NV_SEM_PUSH_DWORDS;
    u64 sem_gva = ch->sem_push_gva + (u64)sem_slot * (NV_SEM_PUSH_DWORDS * 4ull);
    nvgpu_build_sem_release_push(sem_dst, ch->fence_gva + PETRANV_FENCE_VALUE_OFF, seq);
    nv_chan_write_gp(ch, sem_gva, 6u, PETRANV_PUSH_NO_PREFETCH);

    _mm_sfence();
    ch->userd_cpu[NV_USERD_GPPUT_DW] = ch->gp_put;
    _mm_sfence();

    if (ch->inst_in_vram) {
        nv_fb_flush();
    }

    if (c->live && nvgpu_is_live()) {
        /* Ring GA102 Usermode Doorbell at BAR0 + 0xBB0090 (NV_USERMODE_DOORBELL). */
        nv_wr32(NV_USERMODE_DOORBELL, ch->doorbell_token);
    } else {
        /* Diagnostic/QEMU simulation mode: complete fence immediately. */
        ch->userd_cpu[NV_USERD_GPGET_DW] = ch->gp_put;
        *(volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF) = seq;
        *(volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_TS_OFF) = nvgpu_read_ptimer_ns();
    }

    if (out_fence) {
        *out_fence = seq;
    }

    return 1;
}

int nvgpu_chan_wait(NvChannel *ch, u64 fence, u32 timeout_ms)
{
    if (!ch || !ch->used || !ch->fence_cpu) {
        return 0;
    }

    if (!fence) {
        return 1;
    }

    if (fence > ch->last_fence) {
        return 0;
    }

    volatile u64 *fval = (volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF);
    if (*fval >= fence) {
        return 1;
    }

    if (ch->failed) {
        return 0;
    }

    if (!timeout_ms) {
        return 0;
    }

    if (timeout_ms > 30000u) {
        timeout_ms = 30000u;
    }

    u64 deadline = time_us() + (u64)timeout_ms * 1000ull;
    while (*fval < fence) {
        if (time_us() >= deadline) {
            if (timeout_ms >= 3000u) {
                ch->failed = 1;
                kprintf(
                    "nvgpu: ch=%u tok=0x%x fence timeout (want=%llu got=%llu GPGet=%u GPPut=%u)\n",
                    ch->chid, ch->doorbell_token, fence, *fval,
                    ch->userd_cpu ? (ch->userd_cpu[NV_USERD_GPGET_DW] & NV_GPFIFO_MASK) : 0u,
                    ch->gp_put);
                nvgpu_gsp_poll_events();
            }

            return 0;
        }

        sched_sleep((void *)ch, 1);
    }
    return 1;
}

/* ------------------------------------------- Kernel Copy-Engine VRAM Scrubber */
/* Dedicated kernel async-CE context that zeroes arbitrary high-VRAM ranges at
 * full GDDR6X bandwidth (~900 GB/s on GA102) so freshly allocated DEVICE_LOCAL
 * surfaces never leak or flash a previous process's framebuffer contents.
 * All calls run under g_nv_mtx. */

#define NV_SCRUB_PB_GVA  0x0000001000000000ull
#define NV_SCRUB_DST_GVA 0x0000001004000000ull

static NvCtx *s_nv_scrub_ctx;
static NvDmaBuf s_nv_scrub_pb;
static int s_nv_scrub_failed;

void nvgpu_vram_scrub_shutdown(void)
{
    if (!s_nv_scrub_ctx) {
        return;
    }

    NvCtx *c = s_nv_scrub_ctx;
    s_nv_scrub_ctx = NULL;
    s_nv_scrub_failed = 0;

    if (c->chans[0].used) {
        nvgpu_chan_destroy(c, &c->chans[0]);
    }

    if (s_nv_scrub_pb.cpu) {
        nvgpu_vm_unmap(&c->vm, NV_SCRUB_PB_GVA, 1);

        if (nvgpu_is_live()) {
            (void)nvgpu_vm_flush_tlb(&c->vm);
        }

        nv_dma_free(&s_nv_scrub_pb);
    }

    nvgpu_rm_ctx_free(c);
    nvgpu_vm_destroy(&c->vm);
    u64 cpages = (sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE;
    pages_free(c, cpages);
}

static int nv_scrub_ensure_locked(void)
{
    if (s_nv_scrub_ctx) {
        return !s_nv_scrub_ctx->chans[0].failed;
    }

    if (s_nv_scrub_failed || !nvgpu_is_live() || g_nv_quiesced) {
        return 0;
    }

    u64 cpages = (sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE;

    NvCtx *c = (NvCtx *)pages_alloc(cpages, 1);
    if (!c) {
        return 0;
    }

    c->live = 1;

    if (!nvgpu_rm_ctx_alloc(c)) {
        pages_free(c, cpages);
        s_nv_scrub_failed = 1;
        return 0;
    }

    if (!nv_dma_alloc(&s_nv_scrub_pb, PAGE_SIZE) ||
        !nvgpu_vm_map_sysmem(&c->vm, NV_SCRUB_PB_GVA, &s_nv_scrub_pb.pa, 1, 0,
                             PETRANV_VM_COHERENT | PETRANV_VM_VOLATILE) ||
        !nvgpu_chan_create(c, &c->chans[0], 0, PETRANV_ENGINE_COPY)) {
        if (s_nv_scrub_pb.cpu) {
            nvgpu_vm_unmap(&c->vm, NV_SCRUB_PB_GVA, 1);
            nv_dma_free(&s_nv_scrub_pb);
        }

        nvgpu_rm_ctx_free(c);
        nvgpu_vm_destroy(&c->vm);
        pages_free(c, cpages);
        s_nv_scrub_failed = 1;
        return 0;
    }

    s_nv_scrub_ctx = c;
    kprintf("nvgpu: VRAM CE scrubber ready (chid=%u runl=%u tok=0x%x)\n", c->chans[0].chid,
            c->chans[0].runlist_id, c->chans[0].doorbell_token);
    return 1;
}

int nvgpu_vram_zero_ce(u64 vram_off, u64 size)
{
    if (!size) {
        return 1;
    }

    if (!nvgpu_is_live()) {
        return 1; /* simulation mode */
    }

    if ((vram_off & 0xFFFull) || (size & 0xFFFull)) {
        return 0;
    }

    if (!nv_scrub_ensure_locked()) {
        return 0;
    }

    NvCtx *c = s_nv_scrub_ctx;
    NvChannel *ch = &c->chans[0];
    u64 max_mapped_pages = 0;
    int ok = 1;

    u64 off = vram_off, rem = size;
    while (rem > 0) {
        u64 chunk = (rem > NV_SCRUB_CHUNK_BYTES) ? NV_SCRUB_CHUNK_BYTES : rem;

        u64 npages = chunk >> 12;
        if (npages > max_mapped_pages) {
            max_mapped_pages = npages;
        }

        if (!nvgpu_vm_map_vram(&c->vm, NV_SCRUB_DST_GVA, off, npages, 0, PETRANV_VM_WRITE) ||
            !nvgpu_vm_flush_tlb(&c->vm)) {
            ok = 0;
            break;
        }

        u32 ndw = nvgpu_build_dma_fill_push((u32 *)s_nv_scrub_pb.cpu, NV_SCRUB_DST_GVA, chunk, 0u);
        if (!ndw) {
            ok = 0;
            break;
        }

        _mm_sfence();

        PetraNvPushAbi push;
        push.gpu_va = NV_SCRUB_PB_GVA;
        push.dw_count = ndw;
        push.flags = PETRANV_PUSH_NO_PREFETCH;

        u64 fence = 0;
        if (!nvgpu_chan_submit(c, ch, &push, 1, &fence)) {
            ok = 0;
            break;
        }

        /* GDDR6X CE fill finishes 64 MB in < 0.2 ms; spin-wait without dropping g_nv_mtx. */
        volatile u64 *fval = (volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF);
        u64 deadline = time_us() + 2000000ull;
        while (*fval < fence) {
            if (time_us() >= deadline) {
                kprintf(
                    "nvgpu: VRAM CE scrub timeout off=0x%llx chunk=%llu KB want=%llu got=%llu\n",
                    off, chunk >> 10, fence, *fval);
                ch->failed = 1;
                ok = 0;
                break;
            }

            _mm_pause();
        }

        if (!ok) {
            break;
        }

        off += chunk;
        rem -= chunk;
    }

    if (max_mapped_pages) {
        nvgpu_vm_unmap(&c->vm, NV_SCRUB_DST_GVA, max_mapped_pages);
        (void)nvgpu_vm_flush_tlb(&c->vm);
    }

    return ok;
}

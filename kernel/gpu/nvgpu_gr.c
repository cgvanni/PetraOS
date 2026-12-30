/* nvgpu_gr.c -- NVIDIA GA102 GSP-RM 535.113.01 RM context/VASpace setup,
 * FIFO runlist engine discovery, golden GR context initialization, and
 * per-channel GR context buffer promotion.
 *
 * Matches Linux 6.12 Nouveau r535_mmu_promote_vmm(), r535_fifo_runl_ctor(),
 * r535_gr_oneinit(), and r535_gr_promote_ctx().
 */
#include "nvgpu_int.h"

/* ------------------------------------------- r535.113.01 RPC parameter layouts */

typedef struct NvRmVaspaceAllocParams {
    u32 index;
    u32 flags;
    u64 va_size;
    u64 va_start_internal;
    u64 va_limit_internal;
    u32 big_page_size;
    u32 pad0;
    u64 va_base;
} NvRmVaspaceAllocParams;

typedef char nv_va_alloc_size_assert[(sizeof(NvRmVaspaceAllocParams) == 48) ? 1 : -1];

typedef struct NvRmVaspaceCopyLevel {
    u64 phys_addr;
    u64 size;
    u32 aperture;           /* 1 = GMMU_APERTURE_VIDEO */
    u8  page_shift;
    u8  pad[3];
} NvRmVaspaceCopyLevel;

typedef struct NvRmVaspaceCopyRsvdPdes {
    u32 h_subdevice;
    u32 subdevice_id;
    u64 page_size;
    u64 virt_addr_lo;
    u64 virt_addr_hi;
    u32 num_levels_to_copy;
    u32 pad0;
    NvRmVaspaceCopyLevel levels[6];
} NvRmVaspaceCopyRsvdPdes;

typedef char nv_va_copy_size_assert[(sizeof(NvRmVaspaceCopyRsvdPdes) == 184) ? 1 : -1];

typedef struct NvRmFifoDevEntry {
    u32  engine_data[16];
    u32  pbdma_ids[2];
    u32  pbdma_fault_ids[2];
    u32  num_pbdmas;
    char engine_name[16];
} NvRmFifoDevEntry;

typedef struct NvRmFifoDevInfoTable {
    u32              base_index;
    u32              num_entries;
    u8               b_more;
    u8               pad[3];
    NvRmFifoDevEntry entries[32];
} NvRmFifoDevInfoTable;

typedef char nv_fifo_dev_table_size_assert[(sizeof(NvRmFifoDevInfoTable) == 3212) ? 1 : -1];

#define NV_ENG_INFO_RM_ENGINE_TYPE   2u
#define NV_ENG_INFO_RUNLIST          3u

typedef struct NvRmKgrCtxBufInfo {
    u32 size;
    u32 alignment;
} NvRmKgrCtxBufInfo;

typedef struct NvRmKgrGetCtxBufsParams {
    struct {
        NvRmKgrCtxBufInfo engine[25];
    } gr[8];
} NvRmKgrGetCtxBufsParams;

typedef char nv_kgr_ctxbufs_size_assert[(sizeof(NvRmKgrGetCtxBufsParams) == 1600) ? 1 : -1];

typedef struct NvRmPromoteCtxEntry {
    u64 gpu_phys_addr;
    u64 gpu_virt_addr;
    u64 size;
    u32 phys_attr;
    u16 buffer_id;
    u8  b_initialize;
    u8  b_nonmapped;
} NvRmPromoteCtxEntry;

typedef struct NvRmPromoteCtxParams {
    u32 engine_type;
    u32 h_client;
    u32 chid;
    u32 h_chan_client;
    u32 h_object;
    u32 h_virt_memory;
    u64 virt_address;
    u64 size;
    u32 entry_count;
    u32 pad0;
    NvRmPromoteCtxEntry promote_entry[16];
} NvRmPromoteCtxParams;

typedef char nv_promote_ctx_size_assert[(sizeof(NvRmPromoteCtxParams) == 560) ? 1 : -1];

/* Promote buffer IDs & context buffer properties (ctrl0080fifo.h / ctrl2080gpu.h 535.113.01) */
#define GMMU_APERTURE_VIDEO                                                   1u
#define NV2080_CTRL_GPU_INITIALIZE_CTX_GPU_CACHEABLE_NO                       4u

#define NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS                  0x00u
#define NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_PAGEPOOL         0x0Du
#define NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_PATCH            0x10u
#define NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_BUNDLE_CB        0x11u
#define NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_ATTRIBUTE_CB     0x13u
#define NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_RTV_CB_GLOBAL    0x14u
#define NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_FECS_EVENT       0x17u
#define NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_PRIV_ACCESS_MAP  0x18u

#define NV_PROMOTE_BUF_MAIN                    0u
#define NV_PROMOTE_BUF_PATCH                   2u
#define NV_PROMOTE_BUF_BUNDLE_CB               3u
#define NV_PROMOTE_BUF_PAGEPOOL                4u
#define NV_PROMOTE_BUF_ATTRIBUTE_CB            5u
#define NV_PROMOTE_BUF_RTV_CB_GLOBAL           6u
#define NV_PROMOTE_BUF_FECS_EVENT              9u
#define NV_PROMOTE_BUF_PRIV_ACCESS_MAP         10u
#define NV_PROMOTE_BUF_UNRESTRICTED_PRIV_MAP   11u

/* Golden channel alloc struct (mirrors NvRmChanGpfifoParams in nvgpu_fifo.c) */
typedef struct NvGrMemDesc {
    u64 base;
    u64 size;
    u32 address_space;
    u32 cache_attrib;
} NvGrMemDesc;

typedef struct NvGrChanAllocParams {
    u32         h_object_error;
    u32         h_object_buffer;
    u64         gp_fifo_offset;
    u32         gp_fifo_entries;
    u32         flags;
    u32         h_context_share;
    u32         h_va_space;
    u32         h_userd_memory[8];
    u64         userd_offset[8];
    u32         engine_type;
    u32         cid;
    u32         sub_device_id;
    u32         h_object_ecc_error;
    NvGrMemDesc instance_mem;
    NvGrMemDesc userd_mem;
    NvGrMemDesc ramfc_mem;
    NvGrMemDesc mthdbuf_mem;
    u32         h_phys_channel_group;
    u32         internal_flags;
    NvGrMemDesc error_notifier_mem;
    NvGrMemDesc ecc_error_notifier_mem;
    u32         process_id;
    u32         sub_process_id;
    u32         encrypt_iv[3];
    u32         decrypt_iv[3];
    u32         hmac_nonce[8];
} NvGrChanAllocParams;

/* ------------------------------------------- Global GR context metadata */

typedef struct NvGrBufSpec {
    u16 buffer_id;
    u8  page_shift;
    u8  align_shift;
    u8  is_global;
    u8  need_init;
    u8  read_only;
    u8  pad;
    u32 size;
    u64 global_vram_off;
    u8  global_visible;
    u8  global_alloced;
} NvGrBufSpec;

typedef struct NvGrState {
    int         initialized;
    u32         buf_count;
    NvGrBufSpec bufs[NV_GR_MAX_CTXBUFS];
} NvGrState;

static NvGrState s_nv_gr;

static u32 nv_gr_next_handle(void)
{
    if (!g_nv_gsp.next_handle)
        g_nv_gsp.next_handle = 0xBEEF0010u;
    return g_nv_gsp.next_handle++;
}

static u8 nv_order_base_2(u32 v)
{
    if (v <= 1u) return 0;
    u8 shift = 0;
    u32 p = 1u;
    while (p < v && shift < 31u) {
        p <<= 1;
        shift++;
    }
    return shift;
}

/* ------------------------------------------- RM Client/Device/Subdev/VASpace */

int nvgpu_rm_ctx_alloc(NvCtx *c)
{
    if (!c) return 0;
    if (!c->live || !nvgpu_is_live())
        return nvgpu_vm_init_ex(&c->vm, 0, 0);

    u32 h_cli = nv_gr_next_handle();
    u32 h_dev = nv_gr_next_handle();
    u32 h_sub = nv_gr_next_handle();
    u32 h_va  = nv_gr_next_handle();

    /* NV0000_ALLOC_PARAMETERS (108 B): hClient, processID, processName[100] */
    u8 root_params[108];
    memset(root_params, 0, sizeof root_params);
    *(u32 *)(root_params + 0) = h_cli;
    *(u32 *)(root_params + 4) = 0xFFFFFFFFu;

    /* NV0080_ALLOC_PARAMETERS (56 B): deviceId=0, hClientShare=h_cli */
    u8 dev_params[56];
    memset(dev_params, 0, sizeof dev_params);
    *(u32 *)(dev_params + 4) = h_cli;

    /* NV2080_ALLOC_PARAMETERS (4 B): subDeviceId=0 */
    u32 sub_params = 0u;

    /* NV_VASPACE_ALLOCATION_PARAMETERS (48 B): index=0 (GPU_NEW) */
    NvRmVaspaceAllocParams va_params;
    memset(&va_params, 0, sizeof va_params);

    int got_cli = nvgpu_gsp_rm_alloc(h_cli, h_cli, h_cli, NV_CLS_ROOT,
                                     root_params, (u32)sizeof root_params);
    int got_dev = got_cli && nvgpu_gsp_rm_alloc(h_cli, h_cli, h_dev, NV_CLS_DEVICE,
                                                dev_params, (u32)sizeof dev_params);
    int got_sub = got_dev && nvgpu_gsp_rm_alloc(h_cli, h_dev, h_sub, NV_CLS_SUBDEVICE,
                                                &sub_params, (u32)sizeof sub_params);
    int got_va  = got_sub && nvgpu_gsp_rm_alloc(h_cli, h_dev, h_va, NV_CLS_VASPACE_A,
                                                &va_params, (u32)sizeof va_params);
    if (!got_va) {
        kprintf("nvgpu: RM ctx alloc failed (cli=%d dev=%d sub=%d va=%d)\n",
                got_cli, got_dev, got_sub, got_va);
        goto fail_rm;
    }

    if (!nvgpu_vm_init_ex(&c->vm, h_va, 1) || !c->vm.pd3_in_vram) {
        kprintf("nvgpu: GMMU VRAM-root VM init failed (pd3_in_vram=%d)\n", c->vm.pd3_in_vram);
        nvgpu_vm_destroy(&c->vm);
        goto fail_rm;
    }

    /* Register PD3/PD2[0]/PD1[0] with GSP-RM so channel instance blocks use our PDB
       and GSP-RM's server-reserved PDEs live cleanly in [0x20000000..0x3FFFFFFF]. */
    NvRmVaspaceCopyRsvdPdes ctrl;
    memset(&ctrl, 0, sizeof ctrl);
    ctrl.page_size            = NV_VM_RSVD_GVA_END - NV_VM_RSVD_GVA_BASE; /* 0x20000000 */
    ctrl.virt_addr_lo         = NV_VM_RSVD_GVA_BASE;
    ctrl.virt_addr_hi         = NV_VM_RSVD_GVA_END - 1ull;
    ctrl.num_levels_to_copy   = 3u;
    ctrl.levels[0].phys_addr  = c->vm.pd3.pa;
    ctrl.levels[0].size       = 0x20ull;
    ctrl.levels[0].aperture   = GMMU_APERTURE_VIDEO;
    ctrl.levels[0].page_shift = 0x2Fu;
    ctrl.levels[1].phys_addr  = c->vm.pd2_0_pa;
    ctrl.levels[1].size       = 0x1000ull;
    ctrl.levels[1].aperture   = GMMU_APERTURE_VIDEO;
    ctrl.levels[1].page_shift = 0x26u;
    ctrl.levels[2].phys_addr  = c->vm.pd1_0_pa;
    ctrl.levels[2].size       = 0x1000ull;
    ctrl.levels[2].aperture   = GMMU_APERTURE_VIDEO;
    ctrl.levels[2].page_shift = 0x1Du;

    if (!nvgpu_gsp_rm_ctrl(h_cli, h_va, NV90F1_CTRL_CMD_VASPACE_COPY_RSVD_PDES,
                           &ctrl, (u32)sizeof ctrl)) {
        kprintf("nvgpu: NV90F1 COPY_SERVER_RESERVED_PDES failed\n");
        nvgpu_vm_destroy(&c->vm);
        goto fail_rm;
    }

    c->rm_client    = h_cli;
    c->rm_device    = h_dev;
    c->rm_subdevice = h_sub;
    return 1;

fail_rm:
    if (got_va)  nvgpu_gsp_rm_free(h_cli, h_dev, h_va);
    if (got_sub) nvgpu_gsp_rm_free(h_cli, h_dev, h_sub);
    if (got_dev) nvgpu_gsp_rm_free(h_cli, h_cli, h_dev);
    if (got_cli) nvgpu_gsp_rm_free(h_cli, h_cli, h_cli);
    return 0;
}

void nvgpu_rm_ctx_free(NvCtx *c)
{
    if (!c) return;
    if (c->live && nvgpu_is_live() && c->rm_client) {
        if (c->vm.rm_vaspace_handle) {
            nvgpu_gsp_rm_free(c->rm_client, c->rm_device, c->vm.rm_vaspace_handle);
            c->vm.rm_vaspace_handle = 0;
        }
        if (c->rm_subdevice) {
            nvgpu_gsp_rm_free(c->rm_client, c->rm_device, c->rm_subdevice);
            c->rm_subdevice = 0;
        }
        if (c->rm_device) {
            nvgpu_gsp_rm_free(c->rm_client, c->rm_client, c->rm_device);
            c->rm_device = 0;
        }
        nvgpu_gsp_rm_free(c->rm_client, c->rm_client, c->rm_client);
        c->rm_client = 0;
    }
}

/* ------------------------------------------- FIFO Engine & Method Buffer Info */

void nvgpu_fifo_discover_engines(void)
{
    if (g_nv_gsp.engines_probed || !nvgpu_is_live())
        return;

    g_nv_gsp.gr_ce_engine    = NV_ENG_TYPE_COPY0;
    g_nv_gsp.async_ce_engine = NV_ENG_TYPE_COPY0;
    g_nv_gsp.engines_probed  = 1;

    NvRmFifoDevInfoTable *tbl = (NvRmFifoDevInfoTable *)pages_alloc(1, 1);
    if (!tbl) return;

    u32 gr_runlist = 0xFFFFFFFFu;
    u32 gr_pri = 0u, async_pri = 0u;
    u32 found_gr_ce = 0u, found_async_ce = 0u;
    u32 found_async_runl = 0u;

    if (nvgpu_gsp_rm_ctrl(g_nv_gsp.h_internal_client, g_nv_gsp.h_internal_subdev,
                          NV2080_CTRL_CMD_FIFO_GET_DEV_INFO_TABLE,
                          tbl, (u32)sizeof *tbl)) {
        u32 n = tbl->num_entries;
        if (n > 32u) n = 32u;
        for (u32 i = 0; i < n; i++) {
            u32 rmid = tbl->entries[i].engine_data[NV_ENG_INFO_RM_ENGINE_TYPE];
            u32 runl = tbl->entries[i].engine_data[NV_ENG_INFO_RUNLIST];
            if (rmid == NV_ENG_TYPE_GR0 || (rmid >= NV_ENG_TYPE_COPY0 && rmid <= NV_ENG_TYPE_COPY_MAX)) {
                kprintf("nvgpu:   eng[%u] '%s' rm=%u runl=%u d6=0x%x d7=0x%x d8=0x%x d9=0x%x d10=0x%x d11=0x%x\n",
                        i, tbl->entries[i].engine_name, rmid, runl,
                        tbl->entries[i].engine_data[6], tbl->entries[i].engine_data[7],
                        tbl->entries[i].engine_data[8], tbl->entries[i].engine_data[9],
                        tbl->entries[i].engine_data[10], tbl->entries[i].engine_data[11]);
            }
            if (rmid == NV_ENG_TYPE_GR0) {
                gr_runlist = runl;
                /* engine_data[11] holds NV_RUNLIST PRI base on GA102 (0xC00000..0xC0FFFF). */
                for (u32 k = 6u; k < 16u; k++) {
                    u32 v = tbl->entries[i].engine_data[k];
                    if (v >= 0x00400000u && v < 0x01000000u && (v & 0xFFu) == 0u) {
                        gr_pri = v;
                        break;
                    }
                }
            }
        }
        for (u32 i = 0; i < n; i++) {
            u32 rmid = tbl->entries[i].engine_data[NV_ENG_INFO_RM_ENGINE_TYPE];
            u32 runl = tbl->entries[i].engine_data[NV_ENG_INFO_RUNLIST];
            if (rmid >= NV_ENG_TYPE_COPY0 && rmid <= NV_ENG_TYPE_COPY_MAX) {
                if (runl == gr_runlist && !found_gr_ce)
                    found_gr_ce = rmid;
                else if (runl != gr_runlist && !found_async_ce) {
                    found_async_ce = rmid;
                    found_async_runl = runl;
                    for (u32 k = 6u; k < 16u; k++) {
                        u32 v = tbl->entries[i].engine_data[k];
                        if (v >= 0x00400000u && v < 0x01000000u && (v & 0xFFu) == 0u) {
                            async_pri = v;
                            break;
                        }
                    }
                }
            }
        }
        g_nv_gsp.gr_runlist  = (gr_runlist == 0xFFFFFFFFu) ? 0u : gr_runlist;
        u32 gr_cfg = gr_pri ? nv_rd32(gr_pri + 0x004u) : 0u;
        u32 gr_db  = gr_pri ? nv_rd32(gr_pri + 0x008u) : (g_nv_gsp.gr_runlist << 16);
        g_nv_gsp.gr_doorbell = (gr_db >> 16) & 0xFFFFu;
        if (found_gr_ce)    g_nv_gsp.gr_ce_engine    = found_gr_ce;
        u32 ac_cfg = 0u, ac_db = 0u;
        if (found_async_ce) {
            g_nv_gsp.async_ce_engine   = found_async_ce;
            g_nv_gsp.async_ce_runlist  = found_async_runl;
            ac_cfg = async_pri ? nv_rd32(async_pri + 0x004u) : 0u;
            ac_db  = async_pri ? nv_rd32(async_pri + 0x008u) : (found_async_runl << 16);
            g_nv_gsp.async_ce_doorbell = (ac_db >> 16) & 0xFFFFu;
        } else if (found_gr_ce) {
            g_nv_gsp.async_ce_engine   = found_gr_ce;
            g_nv_gsp.async_ce_runlist  = g_nv_gsp.gr_runlist;
            g_nv_gsp.async_ce_doorbell = g_nv_gsp.gr_doorbell;
        }

        kprintf("nvgpu: FIFO engines (%u entries): gr_runl=%u(pri=0x%x cfg=0x%x db=0x%x) gr_ce=%u async_ce=%u(runl=%u pri=0x%x cfg=0x%x db=0x%x)\n",
                n, g_nv_gsp.gr_runlist, gr_pri, gr_cfg, gr_db,
                g_nv_gsp.gr_ce_engine, g_nv_gsp.async_ce_engine,
                g_nv_gsp.async_ce_runlist, async_pri, ac_cfg, ac_db);
    }

    pages_free(tbl, 1);
}

u32 nvgpu_fifo_query_mthdbuf_size(void)
{
    if (g_nv_gsp.mthdbuf_size)
        return g_nv_gsp.mthdbuf_size;
    u32 sz = 32768u;
    if (nvgpu_is_live() && g_nv_gsp.h_internal_client && g_nv_gsp.h_internal_subdev) {
        u32 param = 0;
        if (nvgpu_gsp_rm_ctrl(g_nv_gsp.h_internal_client, g_nv_gsp.h_internal_subdev,
                              NV2080_CTRL_CMD_CE_GET_FAULT_MTHDBUF_SZ,
                              &param, (u32)sizeof param) && param) {
            sz = (param + 0xFFFu) & ~0xFFFu;
        }
    }
    g_nv_gsp.mthdbuf_size = sz;
    return sz;
}

/* ------------------------------------------- GR Context Buffer Allocation */

static int nv_gr_alloc_vram(u64 size, u64 align, int need_zero, u64 *out_off, u8 *out_vis)
{
    u64 sz = (size + PAGE_SIZE - 1ull) & ~(PAGE_SIZE - 1ull);
    if (align < PAGE_SIZE) align = PAGE_SIZE;

    int vis = need_zero || !g_nv_vram_hi;
    NvVramAlloc *al = vis ? g_nv_vram_vis : g_nv_vram_hi;
    if (!al) return 0;

    u64 off = nv_vram_alloc_blk(al, sz, align);
    if (off == ~0ull && !vis && g_nv_vram_vis) {
        vis = 1;
        off = nv_vram_alloc_blk(g_nv_vram_vis, sz, align);
    }
    if (off == ~0ull) return 0;

    if (need_zero) {
        if (!g_nv_bar1 || !nv_span_ok(off, sz, g_nv_bar1_map_size)) {
            nv_vram_free_blk(g_nv_vram_vis, off);
            return 0;
        }
        memset((void *)(g_nv_bar1 + off), 0, (usize)sz);
        nv_fb_flush();
    }

    *out_off = off;
    *out_vis = (u8)(vis ? 1u : 0u);
    return 1;
}

static void nv_gr_free_vram(u64 off, u8 visible)
{
    NvVramAlloc *al = visible ? g_nv_vram_vis : g_nv_vram_hi;
    if (al) nv_vram_free_blk(al, off);
}

/* Promote GR context buffers for either the one-shot golden channel (golden=1)
 * or a normal user GR channel (golden=0). */
static int nv_gr_promote_common(NvCtx *c, u32 h_chan, u64 va_base,
                                int golden, NvGrChanBuf *out_bufs, u32 *out_cnt)
{
    NvRmPromoteCtxParams *ctrl = (NvRmPromoteCtxParams *)pages_alloc(1, 1);
    if (!ctrl) return 0;

    ctrl->engine_type   = NV_ENG_TYPE_GR0;
    ctrl->h_chan_client = c->rm_client;
    ctrl->h_object      = h_chan;

    u64 cur_va = va_base;
    u32 rec_cnt = 0;

    for (u32 i = 0; i < s_nv_gr.buf_count; i++) {
        NvGrBufSpec *sp = &s_nv_gr.bufs[i];
        int do_alloc = golden || !sp->is_global;
        if (!do_alloc && sp->buffer_id == NV_PROMOTE_BUF_UNRESTRICTED_PRIV_MAP)
            continue;

        NvRmPromoteCtxEntry *ent = &ctrl->promote_entry[ctrl->entry_count];
        ent->buffer_id    = sp->buffer_id;
        ent->b_initialize = (u8)((sp->need_init && do_alloc) ? 1u : 0u);
        ent->b_nonmapped  = 0u;

        u64 vram_off = 0;
        u8  visible  = 0;
        u64 npages   = ((u64)sp->size + PAGE_SIZE - 1ull) / PAGE_SIZE;

        if (do_alloc) {
            u64 palign = 1ull << sp->page_shift;
            if (!nv_gr_alloc_vram(sp->size, palign, sp->need_init, &vram_off, &visible)) {
                kprintf("nvgpu: GR ctxbuf %u VRAM alloc failed (sz=0x%x)\n", sp->buffer_id, sp->size);
                goto fail;
            }
            if (golden) {
                sp->global_vram_off = vram_off;
                sp->global_visible  = visible;
                sp->global_alloced  = 1;
            }
            if (sp->buffer_id == NV_PROMOTE_BUF_PRIV_ACCESS_MAP)
                ent->b_nonmapped = 1u;
        } else {
            vram_off = sp->global_vram_off;
            visible  = sp->global_visible;
        }

        u64 gva = 0;
        int mapped = 0;
        if (!ent->b_nonmapped) {
            u64 valign = 1ull << sp->align_shift;
            if (valign < PAGE_SIZE) valign = PAGE_SIZE;
            cur_va = (cur_va + valign - 1ull) & ~(valign - 1ull);
            gva = cur_va;
            cur_va += npages * PAGE_SIZE;

            u32 vflags = NV_VM_FLAG_PRIV | (sp->read_only ? 0u : PETRANV_VM_WRITE);
            if (!nvgpu_vm_map_vram(&c->vm, gva, vram_off, npages, 0, vflags)) {
                kprintf("nvgpu: GR ctxbuf %u GMMU map failed (va=0x%llx)\n", sp->buffer_id, gva);
                if (do_alloc && !golden)
                    nv_gr_free_vram(vram_off, visible);
                goto fail;
            }
            ent->gpu_virt_addr = gva;
            mapped = 1;
        }

        if (ent->b_initialize) {
            ent->gpu_phys_addr = vram_off;
            ent->size          = sp->size;
            ent->phys_attr     = NV2080_CTRL_GPU_INITIALIZE_CTX_GPU_CACHEABLE_NO;
        }

        if (out_bufs && rec_cnt < NV_GR_MAX_CTXBUFS) {
            out_bufs[rec_cnt].vram_off = vram_off;
            out_bufs[rec_cnt].gpu_va   = gva;
            out_bufs[rec_cnt].npages   = npages;
            out_bufs[rec_cnt].owned    = (u8)((do_alloc && !golden) ? 1u : 0u);
            out_bufs[rec_cnt].visible  = visible;
            out_bufs[rec_cnt].mapped   = (u8)mapped;
            rec_cnt++;
        }
        ctrl->entry_count++;
    }

    if (!nvgpu_vm_flush_tlb(&c->vm))
        goto fail;

    int ok = nvgpu_gsp_rm_ctrl(c->rm_client, c->rm_subdevice,
                               NV2080_CTRL_CMD_GPU_PROMOTE_CTX,
                               ctrl, (u32)sizeof *ctrl);
    pages_free(ctrl, 1);
    if (!ok) {
        kprintf("nvgpu: GPU_PROMOTE_CTX failed (golden=%d entries=%u)\n", golden, rec_cnt);
        goto fail_unmap;
    }

    if (out_cnt) *out_cnt = rec_cnt;
    return 1;

fail:
    pages_free(ctrl, 1);
fail_unmap:
    if (out_bufs) {
        for (u32 i = 0; i < rec_cnt; i++) {
            if (out_bufs[i].mapped)
                nvgpu_vm_unmap(&c->vm, out_bufs[i].gpu_va, out_bufs[i].npages);
            if (out_bufs[i].owned)
                nv_gr_free_vram(out_bufs[i].vram_off, out_bufs[i].visible);
        }
    }
    return 0;
}

/* ------------------------------------------- One-Shot Golden GR Context Init */

int nvgpu_gr_init_golden(void)
{
    if (s_nv_gr.initialized)
        return 1;
    if (!nvgpu_is_live() || !g_nv_vram_vis || !g_nv_bar1)
        return 0;

    nvgpu_fifo_discover_engines();

    /* 1. Query static GR context buffer sizes from GSP-RM. */
    NvRmKgrGetCtxBufsParams *info = (NvRmKgrGetCtxBufsParams *)pages_alloc(1, 1);
    if (!info) return 0;

    if (!nvgpu_gsp_rm_ctrl(g_nv_gsp.h_internal_client, g_nv_gsp.h_internal_subdev,
                           NV2080_CTRL_CMD_KGR_GET_CTX_BUFS_INFO,
                           info, (u32)sizeof *info)) {
        kprintf("nvgpu: KGR_GET_CONTEXT_BUFFERS_INFO failed\n");
        pages_free(info, 1);
        return 0;
    }

    static const struct {
        u32 id0;
        u16 id1;
        u8  is_global;
        u8  need_init;
        u8  read_only;
    } k_map[8] = {
        { NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS,                 NV_PROMOTE_BUF_MAIN,            0u, 1u, 0u },
        { NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_PATCH,           NV_PROMOTE_BUF_PATCH,           0u, 1u, 0u },
        { NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_BUNDLE_CB,       NV_PROMOTE_BUF_BUNDLE_CB,       1u, 0u, 0u },
        { NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_PAGEPOOL,        NV_PROMOTE_BUF_PAGEPOOL,        1u, 0u, 0u },
        { NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_ATTRIBUTE_CB,    NV_PROMOTE_BUF_ATTRIBUTE_CB,    1u, 0u, 0u },
        { NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_RTV_CB_GLOBAL,   NV_PROMOTE_BUF_RTV_CB_GLOBAL,   1u, 0u, 0u },
        { NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_FECS_EVENT,      NV_PROMOTE_BUF_FECS_EVENT,      1u, 1u, 0u },
        { NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS_PRIV_ACCESS_MAP, NV_PROMOTE_BUF_PRIV_ACCESS_MAP, 1u, 1u, 1u },
    };

    memset(&s_nv_gr, 0, sizeof s_nv_gr);
    for (u32 i = 0; i < 25u; i++) {
        u32 sz = info->gr[0].engine[i].size;
        int m = -1;
        for (int j = 0; j < 8; j++) {
            if (k_map[j].id0 == i) { m = j; break; }
        }
        if (m < 0 || !sz)
            continue;

        if (k_map[m].id1 == NV_PROMOTE_BUF_MAIN)
            sz = ((sz + 0xFFFu) & ~0xFFFu) + 64u * 0x1000u; /* per-subctx headers */

        u8 page_shift  = (sz >= (1u << 21)) ? 21u : (sz >= (1u << 16)) ? 16u : 12u;
        u8 align_shift = (k_map[m].id1 == NV_PROMOTE_BUF_ATTRIBUTE_CB)
                         ? nv_order_base_2(sz) : page_shift;
        if (s_nv_gr.buf_count >= NV_GR_MAX_CTXBUFS)
            break;

        NvGrBufSpec *sp = &s_nv_gr.bufs[s_nv_gr.buf_count++];
        sp->buffer_id   = k_map[m].id1;
        sp->size        = sz;
        sp->page_shift  = page_shift;
        sp->align_shift = align_shift;
        sp->is_global   = k_map[m].is_global;
        sp->need_init   = k_map[m].need_init;
        sp->read_only   = k_map[m].read_only;

        if (k_map[m].id1 == NV_PROMOTE_BUF_PRIV_ACCESS_MAP &&
            s_nv_gr.buf_count < NV_GR_MAX_CTXBUFS) {
            NvGrBufSpec *dup = &s_nv_gr.bufs[s_nv_gr.buf_count++];
            *dup = *sp;
            dup->buffer_id = NV_PROMOTE_BUF_UNRESTRICTED_PRIV_MAP;
        }
    }
    pages_free(info, 1);

    if (!s_nv_gr.buf_count) {
        kprintf("nvgpu: KGR returned 0 context buffers\n");
        return 0;
    }

    /* 2. Create temporary golden NvCtx + VRAM inst/userd/mthdbuf + ADMIN channel. */
    u64 cpages = (sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE;
    NvCtx *gc = (NvCtx *)pages_alloc(cpages, 1);
    if (!gc) return 0;
    gc->live = 1;

    u64 inst_vram = nv_vram_alloc_blk(g_nv_vram_vis, 0x12000ull, PAGE_SIZE);
    if (inst_vram == ~0ull || !nv_span_ok(inst_vram, 0x12000ull, g_nv_bar1_map_size)) {
        if (inst_vram != ~0ull) nv_vram_free_blk(g_nv_vram_vis, inst_vram);
        pages_free(gc, cpages);
        return 0;
    }
    memset((void *)(g_nv_bar1 + inst_vram), 0, 0x12000u);
    nv_fb_flush();

    int ok = 0;
    u32 h_gchan = 0, h_3d = 0;
    NvGrChanBuf gbufs[NV_GR_MAX_CTXBUFS];
    u32 gbuf_cnt = 0;
    memset(gbufs, 0, sizeof gbufs);

    if (!nvgpu_rm_ctx_alloc(gc))
        goto done;

    /* Write PDB into golden instance block (VRAM aperture = 0). */
    u64 *ginst = (u64 *)(g_nv_bar1 + inst_vram);
    ginst[NV_INST_PDB_LO_QW]    = (gc->vm.pd3.pa & ~0xFFFull) | NV_RAMIN_PAGE_DIR_BASE_VOL_TRUE |
                                  NV_RAMIN_USE_NEW_PT_FORMAT_TRUE | NV_RAMIN_BIG_PAGE_SIZE_64KB;
    ginst[NV_INST_PDB_LIMIT_QW] = NV_GMMU_VA_LIMIT - 1ull;
    _mm_sfence();
    nv_fb_flush();

    h_gchan = nv_gr_next_handle();
    NvGrChanAllocParams *args = (NvGrChanAllocParams *)pages_alloc(1, 1);
    if (!args) goto done;

    args->gp_fifo_offset  = 0ull;
    args->gp_fifo_entries = 0x1000u / 8u;
    args->flags           = NVOS04_FLAGS_PRIVILEGED_CHANNEL_TRUE |
                            (255u << NVOS04_FLAGS_USERD_PAGE_SHIFT) |
                            NVOS04_FLAGS_USERD_PAGE_FIXED;
    args->cid             = (255u << 3);
    args->h_va_space      = gc->vm.rm_vaspace_handle;
    args->engine_type     = NV_ENG_TYPE_GR0;
    args->instance_mem.base          = inst_vram;
    args->instance_mem.size          = 0x1000ull;
    args->instance_mem.address_space = ADDR_FBMEM;
    args->instance_mem.cache_attrib  = NV_MEMORY_UNCACHED;
    args->ramfc_mem.base             = inst_vram;
    args->ramfc_mem.size             = NV_RAMFC_SIZE_VAL;
    args->ramfc_mem.address_space    = ADDR_FBMEM;
    args->ramfc_mem.cache_attrib     = NV_MEMORY_UNCACHED;
    args->userd_mem.base             = inst_vram + 0x1000ull;
    args->userd_mem.size             = 0x200ull;
    args->userd_mem.address_space    = ADDR_FBMEM;
    args->userd_mem.cache_attrib     = NV_MEMORY_UNCACHED;
    args->mthdbuf_mem.base           = inst_vram + 0x2000ull;
    args->mthdbuf_mem.size           = 0x5000ull;
    args->mthdbuf_mem.address_space  = ADDR_FBMEM;
    args->mthdbuf_mem.cache_attrib   = NV_MEMORY_UNCACHED;
    /* PRIVILEGE_ADMIN (1) | ERROR_NOTIFIER_NONE (1<<2) | ECC_NOTIFIER_NONE (1<<4) */
    args->internal_flags = 0x15u;

    int ch_ok = nvgpu_gsp_rm_alloc(gc->rm_client, gc->rm_device, h_gchan,
                                   NV_CLS_GPFIFO_A, args, (u32)sizeof *args);
    pages_free(args, 1);
    if (!ch_ok) {
        h_gchan = 0;
        kprintf("nvgpu: golden GR GPFIFO channel alloc failed\n");
        goto done;
    }

    if (!nv_gr_promote_common(gc, h_gchan, NV_GR_CTX_GVA_BASE, 1, gbufs, &gbuf_cnt))
        goto done;

    /* Allocate + immediately free AMPERE_B (0xC797) to trigger golden ctx init in RM. */
    h_3d = nv_gr_next_handle();
    if (!nvgpu_gsp_rm_alloc(gc->rm_client, h_gchan, h_3d, NV_CLS_AMPERE_B, NULL, 0)) {
        h_3d = 0;
        kprintf("nvgpu: golden AMPERE_B (0xC797) init failed\n");
        goto done;
    }
    nvgpu_gsp_rm_free(gc->rm_client, h_gchan, h_3d);
    h_3d = 0;
    ok = 1;

done:
    if (h_gchan)
        nvgpu_gsp_rm_free(gc->rm_client, gc->rm_device, h_gchan);
    for (u32 i = 0; i < gbuf_cnt; i++) {
        if (gbufs[i].mapped)
            nvgpu_vm_unmap(&gc->vm, gbufs[i].gpu_va, gbufs[i].npages);
    }
    if (gc->vm.active) {
        (void)nvgpu_vm_flush_tlb(&gc->vm);
        nvgpu_rm_ctx_free(gc);
        nvgpu_vm_destroy(&gc->vm);
    }
    nv_vram_free_blk(g_nv_vram_vis, inst_vram);
    pages_free(gc, cpages);

    if (ok) {
        s_nv_gr.initialized = 1;
        kprintf("nvgpu: golden GR context initialized (%u ctxbufs)\n", s_nv_gr.buf_count);
    } else {
        nvgpu_gr_shutdown();
    }
    return ok;
}

void nvgpu_gr_shutdown(void)
{
    for (u32 i = 0; i < s_nv_gr.buf_count; i++) {
        if (s_nv_gr.bufs[i].global_alloced) {
            nv_gr_free_vram(s_nv_gr.bufs[i].global_vram_off, s_nv_gr.bufs[i].global_visible);
            s_nv_gr.bufs[i].global_alloced = 0;
        }
    }
    memset(&s_nv_gr, 0, sizeof s_nv_gr);
}

int nvgpu_gr_promote_channel(NvCtx *c, NvChannel *ch, u32 slot)
{
    if (!c || !ch || !ch->rm_chan_handle || slot >= NV_MAX_CHANS_PER_CTX)
        return 0;
    if (!nvgpu_gr_init_golden())
        return 0;
    u64 va_base = NV_GR_CTX_GVA_BASE + (u64)slot * NV_GR_CTX_GVA_STRIDE;
    return nv_gr_promote_common(c, ch->rm_chan_handle, va_base, 0,
                                ch->gr_bufs, &ch->gr_buf_count);
}

void nvgpu_gr_free_channel(NvCtx *c, NvChannel *ch)
{
    if (!c || !ch || !ch->gr_buf_count)
        return;
    for (u32 i = 0; i < ch->gr_buf_count; i++) {
        if (ch->gr_bufs[i].mapped)
            nvgpu_vm_unmap(&c->vm, ch->gr_bufs[i].gpu_va, ch->gr_bufs[i].npages);
        if (ch->gr_bufs[i].owned)
            nv_gr_free_vram(ch->gr_bufs[i].vram_off, ch->gr_bufs[i].visible);
    }
    memset(ch->gr_bufs, 0, sizeof ch->gr_bufs);
    ch->gr_buf_count = 0;
}

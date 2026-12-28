/* amdgpu_compute.c -- the MEC1 compute queue, its shaders, the GFX0 graphics queue.
 */
#include "amdgpu_int.h"
#include "amdgpu_cs10.h"
#include "amdgpu_cs11.h"

#if AMDGPU_DIAG
/* Minimal RDNA 2 (gfx1030) & RDNA 3 (gfx1103) wave32 compute shaders. */
const u32 k_gfx1030_nop_shader[] = {
    0xBF810000u,                                            /* s_endpgm (GFX10) */
};
static const u32 k_gfx1103_nop_shader[] = {
    0xBFB00000u,                                            /* s_endpgm (GFX11) */
};

static const u32 k_gfx1030_fill_shader[] = {
    0x34020082u,                                            /* v_lshlrev_b32_e32 v1, 2, v0          */
    0x4A0400FFu, 0x50454F53u,                               /* v_add_nc_u32_e32  v2, 0x50454F53, v0 */
    0xDC718000u, 0x00000201u,                               /* global_store_dword v1, v2, s[0:1] glc */
    0xBF810000u,                                            /* s_endpgm                             */
};

/* Multi-workgroup FP32 Vector Add: C[i] = A[i] + B[i] (USER_SGPR=6, TGID_X_EN=1).
   s[0:1]=A, s[2:3]=B, s[4:5]=C, s6=wgid_x, v0=tid (0..31). */
static const u32 k_gfx1030_vecadd_shader[] = {
    0x8F078706u,                                            /* s_lshl_b32 s7, s6, 7 (wgid*128 B)    */
    0x34020082u,                                            /* v_lshlrev_b32_e32 v1, 2, v0          */
    0x4A020207u,                                            /* v_add_nc_u32_e32  v1, s7, v1         */
    0xDC308000u, 0x02000001u,                               /* global_load_dword v2, v1, s[0:1]     */
    0xDC308000u, 0x03020001u,                               /* global_load_dword v3, v1, s[2:3]     */
    0xBF8C0000u,                                            /* s_waitcnt vmcnt(0) expcnt(0) lgkm(0) */
    0x06040702u,                                            /* v_add_f32_e32 v2, v2, v3             */
    0xDC718000u, 0x00040201u,                               /* global_store_dword v1, v2, s[4:5] glc */
    0xBF810000u,                                            /* s_endpgm                             */
};

/* Coalesced FP32 Matrix-Vector Multiply (LLM Decode GEMV):
   y[m] = sum_{k=0..K-1} W[k*M + m] * x[k] (USER_SGPR=8, TGID_X_EN=1, SGPRS=1/16).
   s[0:1]=W, s[2:3]=x, s[4:5]=y, s6=K, s7=M*4, s8=wgid_x, v0=tid (0..31). */
static const u32 k_gfx1030_gemv_shader[] = {
    0x8F098708u,                                            /* 0:  s_lshl_b32 s9, s8, 7             */
    0x34020082u,                                            /* 1:  v_lshlrev_b32_e32 v1, 2, v0      */
    0x4A020209u,                                            /* 2:  v_add_nc_u32_e32  v1, s9, v1     */
    0x7E040280u,                                            /* 3:  v_mov_b32_e32 v2, 0              */
    0xBE890380u,                                            /* 4:  s_mov_b32 s9, 0  (k=0)           */
    0xBE8A0380u,                                            /* 5:  s_mov_b32 s10, 0 (x_off=0)       */
    0xBE8C0300u,                                            /* 6:  s_mov_b32 s12, s0 (W.lo)         */
    0xBE8D0301u,                                            /* 7:  s_mov_b32 s13, s1 (W.hi)         */
    0xF40002C1u, 0x14000000u,                               /* 8:  s_load_dword s11, s[2:3], s10    */
    0xDC308000u, 0x030C0001u,                               /* 10: global_load_dword v3, v1, s[12:13] */
    0xBF8C0000u,                                            /* 12: s_waitcnt vmcnt(0) exp(0) lgkm(0) */
    0x5604060Bu,                                            /* 13: v_fmac_f32_e32 v2, s11, v3       */
    0x800C070Cu,                                            /* 14: s_add_u32 s12, s12, s7           */
    0x820D800Du,                                            /* 15: s_addc_u32 s13, s13, 0           */
    0x800A840Au,                                            /* 16: s_add_u32 s10, s10, 4            */
    0x80098109u,                                            /* 17: s_add_u32 s9, s9, 1              */
    0xBF0A0609u,                                            /* 18: s_cmp_lt_u32 s9, s6              */
    0xBF85FFF4u,                                            /* 19: s_cbranch_scc1 -12 (-> PC=8)     */
    0xDC718000u, 0x00040201u,                               /* 20: global_store_dword v1, v2, s[4:5] glc */
    0xBF810000u,                                            /* 22: s_endpgm                         */
};

/* High-MLP Coalesced Q8_0 Quantized GEMV (2x global_load_dwordx4 + 2x s_load_dwordx16, 155 dw):
   W_qs16[(b*2+h)*M*4 + m*4 + 0..3] = 16 contiguous signed int8 weights per half-block (512 B coalesced)
   W_sc[b*M + m]                    = FP32 block scale d[b, m] (128 B coalesced)
   1,152 bytes of weights + 128 bytes of x in flight per wave before 1 single s_waitcnt!
   USER_SGPR=10, TGID_X_EN=1, VGPRS=1 (16: v0..v15), SGPRS=5 (48: s0..s47). */
static const u32 k_gfx1030_q8_0_gemv_x4[] = {
    0x8F0B870Au, 0x34020082u, 0x4A02020Bu, 0x340E0282u, 0x8F0D8209u, 0x7E040280u, 0xBE8A0380u, 0xBE8B0380u,
    0x7E060280u, 0xF4100402u, 0x16000000u, 0x800CC00Bu, 0xF4100802u, 0x18000000u, 0xDC388000u, 0x08000007u,
    0x80000D00u, 0x82018001u, 0xDC388000u, 0x0C000007u, 0xDC308000u, 0x06020001u, 0x80000D00u, 0x82018001u,
    0x80020902u, 0x82038003u, 0x800BC00Cu, 0xBF8C0000u, 0x34081098u, 0x30080898u, 0x7E080B04u, 0x56060810u,
    0x34081090u, 0x30080898u, 0x7E080B04u, 0x56060811u, 0x34081088u, 0x30080898u, 0x7E080B04u, 0x56060812u,
    0x30081098u, 0x7E080B04u, 0x56060813u, 0x34081298u, 0x30080898u, 0x7E080B04u, 0x56060814u, 0x34081290u,
    0x30080898u, 0x7E080B04u, 0x56060815u, 0x34081288u, 0x30080898u, 0x7E080B04u, 0x56060816u, 0x30081298u,
    0x7E080B04u, 0x56060817u, 0x34081498u, 0x30080898u, 0x7E080B04u, 0x56060818u, 0x34081490u, 0x30080898u,
    0x7E080B04u, 0x56060819u, 0x34081488u, 0x30080898u, 0x7E080B04u, 0x5606081Au, 0x30081498u, 0x7E080B04u,
    0x5606081Bu, 0x34081698u, 0x30080898u, 0x7E080B04u, 0x5606081Cu, 0x34081690u, 0x30080898u, 0x7E080B04u,
    0x5606081Du, 0x34081688u, 0x30080898u, 0x7E080B04u, 0x5606081Eu, 0x30081698u, 0x7E080B04u, 0x5606081Fu,
    0x34081898u, 0x30080898u, 0x7E080B04u, 0x56060820u, 0x34081890u, 0x30080898u, 0x7E080B04u, 0x56060821u,
    0x34081888u, 0x30080898u, 0x7E080B04u, 0x56060822u, 0x30081898u, 0x7E080B04u, 0x56060823u, 0x34081A98u,
    0x30080898u, 0x7E080B04u, 0x56060824u, 0x34081A90u, 0x30080898u, 0x7E080B04u, 0x56060825u, 0x34081A88u,
    0x30080898u, 0x7E080B04u, 0x56060826u, 0x30081A98u, 0x7E080B04u, 0x56060827u, 0x34081C98u, 0x30080898u,
    0x7E080B04u, 0x56060828u, 0x34081C90u, 0x30080898u, 0x7E080B04u, 0x56060829u, 0x34081C88u, 0x30080898u,
    0x7E080B04u, 0x5606082Au, 0x30081C98u, 0x7E080B04u, 0x5606082Bu, 0x34081E98u, 0x30080898u, 0x7E080B04u,
    0x5606082Cu, 0x34081E90u, 0x30080898u, 0x7E080B04u, 0x5606082Du, 0x34081E88u, 0x30080898u, 0x7E080B04u,
    0x5606082Eu, 0x30081E98u, 0x7E080B04u, 0x5606082Fu, 0x56040706u, 0x800A810Au, 0xBF0A080Au, 0xBF85FF70u,
    0xDC718000u, 0x00060201u, 0xBF810000u,
};
#endif

#define STAGE_MEC_EOP_OFF     0x01610000ull     /* 4 KB MEC0 EOP buffer             */
#define STAGE_MEC_MQD_OFF     0x01611000ull     /* 4 KB MEC0 MQD buffer             */
#define STAGE_MEC_CODE_OFF    0x01613000ull     /* 4 KB gfx1030 shader code         */
#define STAGE_MEC_OUT_OFF     0x01614000ull     /* 4 KB gfx1030 compute output      */
#define STAGE_MEC_X_OFF       0x01615000ull     /* 4 KB GEMV input vector x[1024]   */
#define STAGE_MEC_Y_OFF       0x01616000ull     /* 8 KB GEMV output vector y[2048]  */
#define STAGE_GFX_RING_OFF    0x01620000ull     /* 256 KB GFX0 ring (65536 dwords)  */
#define STAGE_GFX_RING_DW     65536u
#define STAGE_GFX_RING_MASK   (STAGE_GFX_RING_DW - 1u)
#define STAGE_GFX_WB_OFF      0x01660000ull     /* 4 KB GFX0 rptr/wptr/test/fence   */
#define STAGE_GFX_CSIB_OFF    0x01661000ull     /* 4 KB RLC_CSIB clear-state IB     */
#define STAGE_GFX_MQD_OFF     0x01662000ull     /* 4 KB v10_gfx_mqd (async GFX ring)*/
#define STAGE_MEC_W_OFF       0x01700000ull     /* 8 MB GEMV weights / VecAdd C     */

/* ------------------------------------------- Stage 2: Live MEC1 Compute Queue & gfx1030 Shaders */

static void grbm_select(u32 me, u32 pipe, u32 queue, u32 vmid)
{
    u32 v = (pipe & 3u) | ((me & 3u) << 2) | ((vmid & 0xFu) << 4) | ((queue & 7u) << 8);
    ip_w32(HWID_GC, s_regs.grbm_gfx_cntl_base, s_regs.grbm_gfx_cntl, v);
    (void)ip_r32(HWID_GC, s_regs.grbm_gfx_cntl_base, s_regs.grbm_gfx_cntl);
}

static void mec0_set_sh_reg(u32 abs_reg, const u32 *vals, u32 count)
{
    mec0_push(PM4_TYPE3(PM4_OP_SET_SH_REG, count + 1u));
    mec0_push(abs_reg - PM4_SH_REG_BASE);
    for (u32 i = 0; i < count; i++) mec0_push(vals[i]);
}

void mec0_acquire_mem_all(void)
{
    /* GFX10.3 ACQUIRE_MEM: invalidate L0/L1/L2 caches before reading uploaded code/data. */
    u32 gcr_cntl = GCR_CNTL_GL2_WB | GCR_CNTL_GL2_INV | GCR_CNTL_GL1_INV |
                   GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV | GCR_CNTL_GLI_INV_ALL;
    mec0_push(PM4_TYPE3(PM4_OP_ACQUIRE_MEM, 7u));
    mec0_push(0u);
    mec0_push(0xFFFFFFFFu);
    mec0_push(0x00FFFFFFu);
    mec0_push(0u);
    mec0_push(0u);
    mec0_push(10u);
    mec0_push(gcr_cntl);
}

#if AMDGPU_DIAG
static void mec0_acquire_mem(void)
{
    mec0_acquire_mem_all();
}
#endif

void mec0_release_mem64(u64 dst_mc, u64 seq)
{
    /* GFX10.3 RELEASE_MEM: CACHE_FLUSH_AND_INV_TS_EVENT (0x14), EOP (5),
       GL2_WB | GLM_WB | GLM_INV | GCR_SEQ | CACHE_POLICY(3), 64-bit imm write. */
    u32 dw1 = 0x14u | (5u << 8) | (1u << 12) | (1u << 13) | (1u << 21) | (1u << 22) | (3u << 25);
    u32 dw2 = (2u << 29);                       /* DATA_SEL=2 (64-bit imm), INT_SEL=0 */
    mec0_push(PM4_TYPE3(PM4_OP_RELEASE_MEM, 7u));
    mec0_push(dw1);
    mec0_push(dw2);
    mec0_push((u32)(dst_mc & ~7ull));
    mec0_push((u32)(dst_mc >> 32));
    mec0_push((u32)seq);
    mec0_push((u32)(seq >> 32));
    mec0_push(0u);
}

static void mec0_acquire_mem_l1(int inv_icache)
{
    /* Invalidate GL1 + vector L0 (GLV) + scalar L0 (GLK) while keeping GL2 hot
       (gc_10_3_0_sh_mask.h). GLI_INV is set at batch start and omitted on intra-batch
       barriers because shaders are immutable within a batch. */
    u32 gcr_cntl = GCR_CNTL_GL1_INV | GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV;
    if (inv_icache) gcr_cntl |= GCR_CNTL_GLI_INV_ALL;
    mec0_push(PM4_TYPE3(PM4_OP_ACQUIRE_MEM, 7u));
    mec0_push(0u);
    mec0_push(0xFFFFFFFFu);
    mec0_push(0x00FFFFFFu);
    mec0_push(0u);
    mec0_push(0u);
    mec0_push(10u);
    mec0_push(gcr_cntl);
}

static void mec0_cs_barrier(void)
{
    /* Synchronous MEC compute barrier: wait for all prior CS waves to complete
       and commit writes to GL2, then invalidate data L0/L1 (no GLI_INV). */
    mec0_push(PM4_TYPE3(PM4_OP_EVENT_WRITE, 1u));
    mec0_push(PM4_EVENT_CS_PARTIAL_FLUSH | PM4_EVENT_INDEX_PARTIAL_FLUSH);
    mec0_acquire_mem_l1(0);
}

void mec0_commit(void)
{
    /* Pad to a 256-dword boundary with single-dw Type-3 NOPs (Linux gfx_v10_0.c
       align_mask = 0xff, nop = PACKET3(NOP, 0x3FFF)). */
    while (s_mec_wptr & 0xFFu)
        mec0_push(PM4_NOP_SINGLE_DW);
    /* Write wptr_wb before the doorbell (Linux gfx_v10_0_ring_set_wptr_compute);
       _mm_sfence orders ring writes before wptr_wb, then one HDP flush publishes both. */
    volatile u64 *wptr_wb = (volatile u64 *)(s_stage_cpu + STAGE_MEC_WB_OFF + 0x40);
    _mm_sfence();
    *wptr_wb = s_mec_wptr;
    amdgpu_hdp_flush();
    amdgpu_write_doorbell64(AMD_DB_MEC0_IDX, s_mec_wptr);
    s_mec_committed = s_mec_wptr;
}

int mec0_ensure_space_ex(u32 need_dw, int mark_fail)
{
    if (s_mec_failed || need_dw + 512u >= STAGE_MEC_RING_DW)
        return 0;

    u32 wptr_mod = (u32)(s_mec_wptr & STAGE_MEC_RING_MASK);
    u32 used = (wptr_mod - s_mec_rptr_cached) & STAGE_MEC_RING_MASK;
    if (used + need_dw + 512u < STAGE_MEC_RING_DW)
        return 1;

    volatile u32 *rptr_wb = (volatile u32 *)(s_stage_cpu + STAGE_MEC_WB_OFF + 0x00);
    u64 t0 = time_us();
    for (;;) {
        amdgpu_hdp_invalidate();
        s_mec_rptr_cached = *rptr_wb & STAGE_MEC_RING_MASK;
        wptr_mod = (u32)(s_mec_wptr & STAGE_MEC_RING_MASK);
        used = (wptr_mod - s_mec_rptr_cached) & STAGE_MEC_RING_MASK;
        if (used + need_dw + 512u < STAGE_MEC_RING_DW)
            return 1;
        if (s_mec_wptr != s_mec_committed)
            mec0_commit();
        u64 dt = time_us() - t0;
        if (dt >= 5000000ull) {
            kprintf("amdgpu: mec0_ensure_space(%u dw) timeout (wptr=%llu rptr=%u, mark_fail=%d)\n",
                    need_dw, s_mec_wptr, s_mec_rptr_cached, mark_fail);
            if (mark_fail)
                ring_mark_failed(&s_mec_failed, "MEC0", "ring space timeout");
            return 0;
        }
        if (dt < 1000ull) {
            _mm_pause();
        } else {
            if (g_proc && g_proc->killed) return 0;
            if (!sched_is_idle()) sched_sleep(&s_mec_wptr, 1);
            else udelay(100);
        }
    }
}

int mec0_ensure_space(u32 need_dw)
{
    return mec0_ensure_space_ex(need_dw, 1);
}

/* Emit a fresh EOP RELEASE_MEM fence with GL2 WB+INV on MEC0 (caller holds s_gpu_mtx).
   Returns the new fence seq, or 0 if MEC0 is unavailable/failed/full. */
u64 mec0_emit_barrier_fence(void)
{
    if (!s_mec_ready || s_mec_failed)
        return 0;
    if (!mec0_ensure_space_ex(16u, 0))
        return 0;
    u64 seq = ++s_mec_fence_seq;
    u64 dst_mc = mec0_fence_mc();
    /* CACHE_FLUSH_AND_INV_TS_EVENT (0x14), EOP (5), GLM_WB|GLM_INV|GL2_INV|GL2_WB|GCR_SEQ */
    u32 dw1 = 0x14u | (5u << 8) | (1u << 12) | (1u << 13) | (1u << 20) | (1u << 21) | (1u << 22) | (3u << 25);
    u32 dw2 = (2u << 29);
    mec0_push(PM4_TYPE3(PM4_OP_RELEASE_MEM, 7u));
    mec0_push(dw1);
    mec0_push(dw2);
    mec0_push((u32)(dst_mc & ~7ull));
    mec0_push((u32)(dst_mc >> 32));
    mec0_push((u32)seq);
    mec0_push((u32)(seq >> 32));
    mec0_push(0u);
    mec0_commit();
    return seq;
}

int amdgpu_mec0_init(void)
{
    if (s_gpu_quiesced || s_mec_failed) return 0;
    if (s_mec_ready) return 1;
    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) return 0;
    if (!amdgpu_gc_common_init()) return 0;

    /* Unhalt MEC (gfx_v10_0_cp_compute_enable / gfx_v11_0_cp_compute_enable). */
    if (s_regs.use_rs64) {
        u32 rs = ip_r32(HWID_GC, 1, GC11_CP_MEC_RS64_CNTL);
        rs &= ~(CP_MEC_RS64_INV_ICACHE | CP_MEC_RS64_PIPES_RESET | CP_MEC_RS64_HALT);
        rs |= CP_MEC_RS64_PIPES_ACTIVE;
        ip_w32(HWID_GC, 1, GC11_CP_MEC_RS64_CNTL, rs);
    } else {
        ip_w32(HWID_GC, s_regs.cp_mec_cntl_base, s_regs.cp_mec_cntl, 0u);
    }
    udelay(50);

    stage_zero_vram(STAGE_MEC_RING_OFF, STAGE_MEC_RING_DW * 4u);
    stage_zero_vram(STAGE_MEC_EOP_OFF,  4096);
    stage_zero_vram(STAGE_MEC_MQD_OFF,  4096);
    stage_zero_vram(STAGE_MEC_WB_OFF,   4096);
    {
        volatile u32 *nop_ib = (volatile u32 *)(s_stage_cpu + STAGE_MEC_NOP_IB_OFF);
        for (u32 i = 0; i < 8u; i++)
            nop_ib[i] = PM4_NOP_SINGLE_DW;
    }
    amdgpu_hdp_flush();
    s_mec_wptr = 0;
    s_mec_committed = 0;
    s_mec_rptr_cached = 0;
    s_mec_static_init = 0;
    s_mec_fence_seq = 0;
    amdgpu_disp_on_mec_reset();
    if (s_host_fence_va)
        *(volatile u64 *)((volatile u8 *)s_host_fence_va + PETRAGPU_FENCE_MEC_OFF) = 0ull;

    u64 ring_mc = stage_mc_addr(STAGE_MEC_RING_OFF);
    u64 eop_mc  = stage_mc_addr(STAGE_MEC_EOP_OFF);
    u64 mqd_mc  = stage_mc_addr(STAGE_MEC_MQD_OFF);
    u64 rptr_mc = stage_mc_addr(STAGE_MEC_WB_OFF + 0x00);
    u64 wptr_mc = stage_mc_addr(STAGE_MEC_WB_OFF + 0x40);

    /* Register KIQ (ME=1, Pipe=0, Queue=0) with RLC (gfx_v10_0 / gfx_v11_0). */
    u32 sched = (ip_r32(HWID_GC, 1, s_regs.rlc_cp_schedulers) & 0xFFFFFF00u) | (1u << 5);
    ip_w32(HWID_GC, 1, s_regs.rlc_cp_schedulers, sched);
    ip_w32(HWID_GC, 1, s_regs.rlc_cp_schedulers, sched | 0x80u);

    /* Select ME=1 (MEC1), Pipe=0, Queue=0, VMID=0 (gfx_v10_0_kiq_init_register). */
    grbm_select(1, 0, 0, 0);

    /* Disable wptr polling & dequeue if active. */
    ip_w32(HWID_GC, 0, GC_CP_PQ_WPTR_POLL_CNTL,
           ip_r32(HWID_GC, 0, GC_CP_PQ_WPTR_POLL_CNTL) & ~(1u << 31));
    if (ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u) {
        ip_w32(HWID_GC, 0, GC_CP_HQD_DEQUEUE_REQ, 1u);
        u64 t0 = time_us();
        for (;;) {
            if (!(ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u)) break;
            if (time_us() - t0 >= 10000ull) break;
            amdgpu_poll_pause(t0, 10u, &s_mec_ready);
        }
        /* If drain timed out on an already-active HQD (e.g. after warm reload), force wavefront reset (DEQUEUE_REQ=2). */
        if (ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u) {
            ip_w32(HWID_GC, 0, GC_CP_HQD_DEQUEUE_REQ, 2u);
            t0 = time_us();
            for (;;) {
                if (!(ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u)) break;
                if (time_us() - t0 >= 50000ull) break;
                amdgpu_poll_pause(t0, 10u, &s_mec_ready);
            }
            if (ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u) {
                ip_w32(HWID_GC, 0, GC_CP_HQD_DEQUEUE_REQ, 0u);
                grbm_select(0, 0, 0, 0);
                kprintf("amdgpu: MEC0 HQD dequeue timed out (still active)\n");
                s_mec_failed = 1;
                return 0;
            }
        }
        ip_w32(HWID_GC, 0, GC_CP_HQD_DEQUEUE_REQ, 0u);
        ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_RPTR, 0u);
        ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_WPTR_LO, 0u);
        ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_WPTR_HI, 0u);
    }

    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_DOORBELL_CNTL, 0u);

    ip_w32(HWID_GC, 0, GC_CP_HQD_EOP_BASE_LO, (u32)(eop_mc >> 8));
    ip_w32(HWID_GC, 0, GC_CP_HQD_EOP_BASE_HI, (u32)(eop_mc >> 40));
    ip_w32(HWID_GC, 0, GC_CP_HQD_EOP_CONTROL,
           (ip_r32(HWID_GC, 0, GC_CP_HQD_EOP_CONTROL) & ~0x3Fu) | 9u); /* 2^(9+1)=1024 dw */

    ip_w32(HWID_GC, 0, GC_CP_MQD_BASE_LO, (u32)mqd_mc & ~3u);
    ip_w32(HWID_GC, 0, GC_CP_MQD_BASE_HI, (u32)(mqd_mc >> 32));
    ip_w32(HWID_GC, 0, GC_CP_MQD_CONTROL, 0u);

    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_BASE_LO, (u32)(ring_mc >> 8));
    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_BASE_HI, (u32)(ring_mc >> 40));

    /* QUEUE_SIZE=15 (2^16=65536 dw = 256 KB), RPTR_BLOCK=9, UNORD_DISPATCH|PRIV|KMD_QUEUE. */
    u32 pq_cntl = 15u | (9u << HQD_PQ_RPTR_BLOCK_SHIFT) |
                  HQD_PQ_UNORD_DISPATCH | HQD_PQ_PRIV_STATE | HQD_PQ_KMD_QUEUE;
    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_CONTROL, pq_cntl);

    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_RPTR_ADDR_LO, (u32)rptr_mc & ~3u);
    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_RPTR_ADDR_HI, (u32)(rptr_mc >> 32) & 0xFFFFu);
    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_WPTR_POLL_LO, (u32)wptr_mc & ~3u);
    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_WPTR_POLL_HI, (u32)(wptr_mc >> 32) & 0xFFFFu);

    /* Enable MEC doorbell range (KIQ 0x00 .. userqueue_end 0x8a, in bytes = (idx*2)<<2). */
    ip_w32(HWID_GC, 0, GC_CP_MEC_DB_RANGE_LO, 0u);
    ip_w32(HWID_GC, 0, GC_CP_MEC_DB_RANGE_HI, (0x08Au * 2u) << 2);

    u32 db_cntl = (AMD_DB_MEC0_IDX << 2) | HQD_DB_ENABLE;
    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_DOORBELL_CNTL, db_cntl);

    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_WPTR_LO, 0u);
    ip_w32(HWID_GC, 0, GC_CP_HQD_PQ_WPTR_HI, 0u);
    ip_w32(HWID_GC, 0, GC_CP_HQD_VMID, 0u);
    ip_w32(HWID_GC, 0, GC_CP_HQD_PERSISTENT_STATE, (0x53u << 8)); /* PRELOAD_SIZE = 0x53 */
    ip_w32(HWID_GC, 0, GC_CP_HQD_IB_CONTROL, (3u << HQD_IB_MIN_IB_AVAIL_SHIFT));

    ip_w32(HWID_GC, 0, GC_CP_HQD_ACTIVE, 1u);
    ip_w32(HWID_GC, 0, GC_CP_PQ_STATUS, ip_r32(HWID_GC, 0, GC_CP_PQ_STATUS) | (1u << 1));

    grbm_select(0, 0, 0, 0);
    s_mec_ready = 1;
    return 1;
}

#if AMDGPU_DIAG
static void mec0_dump_fault(const char *tag)
{
    grbm_select(1, 0, 0, 0);
    u32 act  = ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE);
    u32 rptr = ip_r32(HWID_GC, 0, GC_CP_HQD_PQ_RPTR);
    u32 wptr = ip_r32(HWID_GC, 0, GC_CP_HQD_PQ_WPTR_LO);
    u32 db   = ip_r32(HWID_GC, 0, GC_CP_HQD_PQ_DOORBELL_CNTL);
    u32 pqs  = ip_r32(HWID_GC, 0, GC_CP_PQ_STATUS);
    grbm_select(0, 0, 0, 0);
    kprintf("    [%s] HQD_ACT=0x%x RPTR=0x%x WPTR=0x%x DB=0x%08x PQS=0x%08x CP_STAT=0x%08x FAULT=0x%08x\n",
            tag, act, rptr, wptr, db, pqs,
            ip_r32(HWID_GC, 0, GC_CP_STAT), ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS));
}

static volatile u64 *mec0_fence_ptr(void)
{
    if (s_gart_ready && s_host_fence_va)
        return (volatile u64 *)((volatile u8 *)s_host_fence_va + PETRAGPU_FENCE_MEC_OFF);
    return (volatile u64 *)(s_stage_cpu + STAGE_MEC_WB_OFF + 0xC0);
}
#endif

static int mec0_wait_u64(volatile u64 *ptr, u64 expect, u32 timeout_ms, int ignore_killed)
{
    u64 t0 = time_us();
    u64 limit_us = (u64)timeout_ms * 1000ull;
    for (;;) {
        amdgpu_hdp_invalidate();
        if (*ptr >= expect) return 1;
        u64 dt = time_us() - t0;
        if (dt >= limit_us) return 0;
        if (dt < 500ull) {
            _mm_pause();
        } else if (dt < 1000ull) {
            udelay(10);
        } else {
            /* Yield BKL after 1 ms so desktop/Ctrl+C stay responsive on long waits or hangs. */
            if (!ignore_killed && g_proc && g_proc->killed) return 0;
            if (!sched_is_idle()) sched_sleep(&s_mec_fence_seq, 1);
            else udelay(100);
        }
    }
}

static int mec0_wait_host_fence(u64 expect, u32 timeout_ms, int ignore_killed)
{
    volatile u64 *ptr = (volatile u64 *)((volatile u8 *)s_host_fence_va + PETRAGPU_FENCE_MEC_OFF);
    _mm_lfence();
    if (*ptr >= expect) return 1;
    if (timeout_ms == 0u) return 0;

    u64 t0 = time_us();
    u64 limit_us = (u64)timeout_ms * 1000ull;
    u64 spin_lim = (limit_us < 1000ull) ? limit_us : 1000ull;
    int held = bkl_held();

    /* Release BKL during the short spin + sub-millisecond poll (up to 1 ms) so
       game/compositor threads on other CPUs are never serialized while waiting
       for MEC0 completion, and fences finishing between 0.5-1 ms avoid a 1 ms tick. */
    if (held) {
        bkl_unlock();
        _enable();
    }
    int done = 0;
    for (;;) {
        _mm_lfence();
        if (*ptr >= expect) { done = 1; break; }
        if (s_mec_failed) break;
        u64 dt = time_us() - t0;
        if (dt >= spin_lim) break;
        if (dt < 100ull) _mm_pause();
        else if (dt < 500ull) udelay(5);
        else udelay(50);
    }
    if (held) {
        _disable();
        bkl_lock();
    }
    if (done) return 1;

    for (;;) {
        _mm_lfence();
        if (*ptr >= expect) return 1;
        u64 dt = time_us() - t0;
        if (dt >= limit_us) return 0;
        if (!ignore_killed && g_proc && g_proc->killed) return 0;
        if (!sched_is_idle()) {
            sched_sleep(&s_mec_fence_seq, 1);
        } else if (bkl_held()) {
            bkl_unlock();
            _enable();
            udelay(100);
            _disable();
            bkl_lock();
        } else {
            udelay(100);
        }
    }
}

int mec0_wait_fence_ex(u64 expect, u32 timeout_ms, int ignore_killed, int mark_fail)
{
    if (s_mec_failed) timeout_ms = 0;           /* read the fence once, do not wait */
    int r;
    if (s_gart_ready && s_host_fence_va)
        r = mec0_wait_host_fence(expect, timeout_ms, ignore_killed);
    else
        r = mec0_wait_u64((volatile u64 *)(s_stage_cpu + STAGE_MEC_WB_OFF + 0xC0), expect, timeout_ms, ignore_killed);
    if (!r && mark_fail && (ignore_killed || !(g_proc && g_proc->killed))) {
        if (!s_mec_failed) {
            u64 got = (s_gart_ready && s_host_fence_va)
                ? *(volatile u64 *)((volatile u8 *)s_host_fence_va + PETRAGPU_FENCE_MEC_OFF)
                : *(volatile u64 *)(s_stage_cpu + STAGE_MEC_WB_OFF + 0xC0);
            grbm_select(1, 0, 0, 0);
            u32 act  = ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE);
            u32 rptr = ip_r32(HWID_GC, 0, GC_CP_HQD_PQ_RPTR);
            u32 wptr = ip_r32(HWID_GC, 0, GC_CP_HQD_PQ_WPTR_LO);
            grbm_select(0, 0, 0, 0);
            AmdVmFault vf;
            amdgpu_read_vm_fault_raw(&vf);
            kprintf("amdgpu: MEC0 timeout expect=%llu got=%llu sw_wptr=%llu HQD_ACT=0x%x RPTR=0x%x WPTR=0x%x CP_STAT=0x%08x FAULT=0x%08x FADDR=0x%llx\n",
                    expect, got, s_mec_wptr, act, rptr, wptr,
                    ip_r32(HWID_GC, 0, GC_CP_STAT), vf.status, vf.fault_addr);
        }
        ring_mark_failed(&s_mec_failed, "MEC0", "fence wait timeout");
    }
    return r;
}

int mec0_wait_fence(u64 expect, u32 timeout_ms)
{
    return mec0_wait_fence_ex(expect, timeout_ms, 0, 1);
}

int mec0_submit_dispatch_ex(const PetraGpuDispatchAbi *d, int emit_fence, u64 *fence_out, int mark_fail)
{
    u32 se_all = 0xFFFFFFFFu;
    u32 pgm[2] = { (u32)(d->shader_va >> 8), (u32)(d->shader_va >> 40) };
    u32 rsrc[2] = { d->rsrc1, d->rsrc2 };
    u32 rsrc3 = d->rsrc3, rlim = 0u;
    u32 nt[3] = { d->local_x ? d->local_x : 32u,
                  d->local_y ? d->local_y : 1u,
                  d->local_z ? d->local_z : 1u };
    u32 gx = d->grid_x ? d->grid_x : 1u;
    u32 gy = d->grid_y ? d->grid_y : 1u;
    u32 gz = d->grid_z ? d->grid_z : 1u;
    int barrier = (d->num_user_sgprs & 0x80000000u) != 0;
    u32 n_ud = (d->num_user_sgprs & 0xFFu) <= 16u ? (d->num_user_sgprs & 0xFFu) : 16u;

    /* 80 dw covers the largest dispatch: barrier 10 + static state 31 + user data 18
       + DISPATCH_DIRECT 5 + RELEASE_MEM 8 = 72 dw. */
    if (!mec0_ensure_space_ex(80u, mark_fail))
        return 0;

    /* Barrier between dependent chained dispatches, or L0/L1/I$ inv at start of a new batch. */
    if (barrier)
        mec0_cs_barrier();
    else if (s_mec_wptr == s_mec_committed)
        mec0_acquire_mem_l1(1);
    if (!s_mec_static_init) {
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE0, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE1, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE2, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE3, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_RSRC3, &rsrc3, 1);
        mec0_set_sh_reg(AMD_COMPUTE_RESOURCE_LIMITS, &rlim, 1);
        mec0_set_sh_reg(AMD_COMPUTE_NUM_THREAD_X, nt, 3);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_LO, pgm, 2);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_RSRC1, rsrc, 2);
        s_mec_static_init = 1;
        s_mec_last_pgm = d->shader_va;
        s_mec_last_rsrc1 = rsrc[0];
        s_mec_last_rsrc2 = rsrc[1];
        s_mec_last_rsrc3 = rsrc3;
        s_mec_last_nt[0] = nt[0]; s_mec_last_nt[1] = nt[1]; s_mec_last_nt[2] = nt[2];
    } else {
        if (d->shader_va != s_mec_last_pgm) {
            mec0_set_sh_reg(AMD_COMPUTE_PGM_LO, pgm, 2);
            s_mec_last_pgm = d->shader_va;
        }
        if (rsrc[0] != s_mec_last_rsrc1 || rsrc[1] != s_mec_last_rsrc2) {
            mec0_set_sh_reg(AMD_COMPUTE_PGM_RSRC1, rsrc, 2);
            s_mec_last_rsrc1 = rsrc[0];
            s_mec_last_rsrc2 = rsrc[1];
        }
        if (rsrc3 != s_mec_last_rsrc3) {
            mec0_set_sh_reg(AMD_COMPUTE_PGM_RSRC3, &rsrc3, 1);
            s_mec_last_rsrc3 = rsrc3;
        }
        if (nt[0] != s_mec_last_nt[0] || nt[1] != s_mec_last_nt[1] || nt[2] != s_mec_last_nt[2]) {
            mec0_set_sh_reg(AMD_COMPUTE_NUM_THREAD_X, nt, 3);
            s_mec_last_nt[0] = nt[0]; s_mec_last_nt[1] = nt[1]; s_mec_last_nt[2] = nt[2];
        }
    }
    if (n_ud) mec0_set_sh_reg(AMD_COMPUTE_USER_DATA_0, d->user_sgprs, n_ud);
    mec0_push(PM4_TYPE3(PM4_OP_DISPATCH_DIRECT, 4u));
    mec0_push(gx); mec0_push(gy); mec0_push(gz);
    mec0_push(PM4_DISPATCH_INIT_WAVE32);

    if (emit_fence) {
        u64 fence_mc = mec0_fence_mc();
        u64 fseq = ++s_mec_fence_seq;
        mec0_release_mem64(fence_mc, fseq);
        mec0_commit();
        if (fence_out) *fence_out = fseq;
        return 1;
    }
    if (s_mec_wptr - s_mec_committed >= 4096u)
        mec0_commit();
    if (fence_out) *fence_out = 0;
    return 1;
}

int mec0_submit_dispatch(const PetraGpuDispatchAbi *d, int emit_fence, u64 *fence_out)
{
    return mec0_submit_dispatch_ex(d, emit_fence, fence_out, 1);
}

/* Compile a validated descriptor array into a self-contained GFX10.3 MEC PM4 stream.
   When out == NULL, returns the exact dword count without writing (sizing pass). */
u32 mec0_compile_ib(const PetraGpuDispatchAbi *descs, u32 count, volatile u32 *out, u32 cap_dw)
{
    u32 n = 0;
#define IB_PUSH(v) do { if (out) { if (n >= cap_dw) return 0; out[n] = (u32)(v); } n++; } while (0)
#define IB_SET_SH(reg, vals, cnt) do { \
    IB_PUSH(PM4_TYPE3(PM4_OP_SET_SH_REG, (cnt) + 1u)); \
    IB_PUSH((reg) - PM4_SH_REG_BASE); \
    for (u32 _k = 0; _k < (cnt); _k++) IB_PUSH((vals)[_k]); \
} while (0)
#define IB_ACQUIRE_L1(gcr) do { \
    IB_PUSH(PM4_TYPE3(PM4_OP_ACQUIRE_MEM, 7u)); \
    IB_PUSH(0u); IB_PUSH(0xFFFFFFFFu); IB_PUSH(0x00FFFFFFu); \
    IB_PUSH(0u); IB_PUSH(0u); IB_PUSH(10u); IB_PUSH(gcr); \
} while (0)

    u32 se_all = 0xFFFFFFFFu, rlim = 0u;
    u64 last_pgm = 0;
    u32 last_rsrc1 = 0, last_rsrc2 = 0, last_rsrc3 = 0;
    u32 last_nt[3] = { 0, 0, 0 };

    /* Invalidate L0/L1/I$ at IB start so every execution sees fresh shader code & data. */
    IB_ACQUIRE_L1(GCR_CNTL_GL1_INV | GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV | GCR_CNTL_GLI_INV_ALL);

    for (u32 i = 0; i < count; i++) {
        const PetraGpuDispatchAbi *d = &descs[i];
        u32 pgm[2]  = { (u32)(d->shader_va >> 8), (u32)(d->shader_va >> 40) };
        u32 rsrc[2] = { d->rsrc1, d->rsrc2 };
        u32 rsrc3   = d->rsrc3;
        u32 nt[3]   = { d->local_x ? d->local_x : 32u,
                        d->local_y ? d->local_y : 1u,
                        d->local_z ? d->local_z : 1u };
        u32 gx = d->grid_x ? d->grid_x : 1u;
        u32 gy = d->grid_y ? d->grid_y : 1u;
        u32 gz = d->grid_z ? d->grid_z : 1u;
        int barrier = (d->num_user_sgprs & PETRAGPU_DISPATCH_BARRIER) != 0;
        u32 n_ud = (d->num_user_sgprs & 0xFFu) <= 16u ? (d->num_user_sgprs & 0xFFu) : 16u;

        if (barrier) {
            IB_PUSH(PM4_TYPE3(PM4_OP_EVENT_WRITE, 1u));
            IB_PUSH(PM4_EVENT_CS_PARTIAL_FLUSH | PM4_EVENT_INDEX_PARTIAL_FLUSH);
            IB_ACQUIRE_L1(GCR_CNTL_GL1_INV | GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV);
        }
        if (i == 0) {
            IB_SET_SH(AMD_COMPUTE_STATIC_SE0, &se_all, 1u);
            IB_SET_SH(AMD_COMPUTE_STATIC_SE1, &se_all, 1u);
            IB_SET_SH(AMD_COMPUTE_STATIC_SE2, &se_all, 1u);
            IB_SET_SH(AMD_COMPUTE_STATIC_SE3, &se_all, 1u);
            IB_SET_SH(AMD_COMPUTE_PGM_RSRC3, &rsrc3, 1u);
            IB_SET_SH(AMD_COMPUTE_RESOURCE_LIMITS, &rlim, 1u);
            IB_SET_SH(AMD_COMPUTE_NUM_THREAD_X, nt, 3u);
            IB_SET_SH(AMD_COMPUTE_PGM_LO, pgm, 2u);
            IB_SET_SH(AMD_COMPUTE_PGM_RSRC1, rsrc, 2u);
            last_pgm = d->shader_va;
            last_rsrc1 = rsrc[0]; last_rsrc2 = rsrc[1]; last_rsrc3 = rsrc3;
            last_nt[0] = nt[0]; last_nt[1] = nt[1]; last_nt[2] = nt[2];
        } else {
            if (d->shader_va != last_pgm) {
                IB_SET_SH(AMD_COMPUTE_PGM_LO, pgm, 2u);
                last_pgm = d->shader_va;
            }
            if (rsrc[0] != last_rsrc1 || rsrc[1] != last_rsrc2) {
                IB_SET_SH(AMD_COMPUTE_PGM_RSRC1, rsrc, 2u);
                last_rsrc1 = rsrc[0]; last_rsrc2 = rsrc[1];
            }
            if (rsrc3 != last_rsrc3) {
                IB_SET_SH(AMD_COMPUTE_PGM_RSRC3, &rsrc3, 1u);
                last_rsrc3 = rsrc3;
            }
            if (nt[0] != last_nt[0] || nt[1] != last_nt[1] || nt[2] != last_nt[2]) {
                IB_SET_SH(AMD_COMPUTE_NUM_THREAD_X, nt, 3u);
                last_nt[0] = nt[0]; last_nt[1] = nt[1]; last_nt[2] = nt[2];
            }
        }
        if (n_ud) IB_SET_SH(AMD_COMPUTE_USER_DATA_0, d->user_sgprs, n_ud);
        IB_PUSH(PM4_TYPE3(PM4_OP_DISPATCH_DIRECT, 4u));
        IB_PUSH(gx); IB_PUSH(gy); IB_PUSH(gz);
        IB_PUSH(PM4_DISPATCH_INIT_WAVE32);
    }

    /* Pad IB to 8-dword alignment with single-dw Type-3 NOPs. */
    while (n & 7u)
        IB_PUSH(PM4_NOP_SINGLE_DW);
#undef IB_ACQUIRE_L1
#undef IB_SET_SH
#undef IB_PUSH
    return n;
}

#if AMDGPU_DIAG
void amdgpu_cmd_compute(void)
{
    if (gpu_active_ctx_count() > 0) {
        kprintf("  compute: refused while a Ring-3 GPU context is active\n");
        return;
    }
    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) {
        kprintf("  compute: no live AMD GPU BAR5/BAR0/BAR2 available\n");
        return;
    }
    if (!s_psp_booted && ip_r32(HWID_GC, 0, SDMA0_UCODE_CHECKSUM) == 0) {
        kprintf("  compute: PSP not booted yet -> running pspboot first...\n");
        if (!amdgpu_cmd_pspboot()) {
            kprintf("  compute: aborted (pspboot failed)\n");
            return;
        }
    }
    kmutex_lock(&s_gpu_mtx);
    int init_ok = amdgpu_setup_gart() && amdgpu_mec0_init();
    kmutex_unlock(&s_gpu_mtx);
    if (!init_ok) {
        kprintf("  compute: failed to initialize GCVM or MEC0 compute queue\n");
        return;
    }

    kprintf("  GFX10.3 MEC1 live compute test (ring MC=0x%llx, DB_IDX=0x%x):\n",
            stage_mc_addr(STAGE_MEC_RING_OFF), AMD_DB_MEC0_IDX);

    volatile u32 *wd_wb    = (volatile u32 *)(s_stage_cpu + STAGE_MEC_WB_OFF + 0x80);
    volatile u64 *fence_wb = mec0_fence_ptr();
    u64 wd_mc    = stage_mc_addr(STAGE_MEC_WB_OFF + 0x80);
    u64 fence_mc = mec0_fence_mc();

    /* [1/5] MEC1 PM4 PACKET3_WRITE_DATA (DST_SEL=5 TC_L2, WR_CONFIRM=1) via BAR2 doorbell. */
    *wd_wb = 0xCAFEDEADu;
    amdgpu_hdp_flush();
    u64 t0 = time_us();
    kmutex_lock(&s_gpu_mtx);
    int sp1 = mec0_ensure_space(16u);
    if (sp1) {
        mec0_push(PM4_TYPE3(PM4_OP_WRITE_DATA, 4u));
        mec0_push(PM4_WRITE_DATA_DST_TC_L2 | PM4_WRITE_DATA_WR_CONFIRM);
        mec0_push((u32)wd_mc);
        mec0_push((u32)(wd_mc >> 32));
        mec0_push(0x12345678u);
        mec0_commit();
    }
    kmutex_unlock(&s_gpu_mtx);
    if (!sp1 || !sdma0_wait_u32(wd_wb, 0x12345678u, 500)) {
        kprintf("    [1/5] MEC1 PM4 WRITE_DATA: FAIL (got 0x%08x, exp 0x12345678)\n", *wd_wb);
        mec0_dump_fault("MEC_WD");
        return;
    }
    kprintf("    [1/5] MEC1 PM4 WRITE_DATA (BAR2 doorbell): PASS (%llu us)\n", time_us() - t0);

    /* Copy shader(s) into 256-byte aligned slots in VRAM code buffer. */
    stage_zero_vram(STAGE_MEC_CODE_OFF, 4096);
    if (s_regs.is_gfx11) {
        stage_memcpy_to_vram(STAGE_MEC_CODE_OFF + 0x000, k_gfx1103_nop_shader, sizeof k_gfx1103_nop_shader);
    } else {
        stage_memcpy_to_vram(STAGE_MEC_CODE_OFF + 0x000, k_gfx1030_nop_shader,    sizeof k_gfx1030_nop_shader);
        stage_memcpy_to_vram(STAGE_MEC_CODE_OFF + 0x100, k_gfx1030_fill_shader,   sizeof k_gfx1030_fill_shader);
        stage_memcpy_to_vram(STAGE_MEC_CODE_OFF + 0x200, k_gfx1030_vecadd_shader, sizeof k_gfx1030_vecadd_shader);
        stage_memcpy_to_vram(STAGE_MEC_CODE_OFF + 0x300, k_gfx1030_gemv_shader,   sizeof k_gfx1030_gemv_shader);
        stage_memcpy_to_vram(STAGE_MEC_CODE_OFF + 0x400, k_gfx1030_q8_0_gemv_x4,  sizeof k_gfx1030_q8_0_gemv_x4);
    }
    stage_zero_vram(STAGE_MEC_OUT_OFF, 4096);
    amdgpu_hdp_flush();

    /* [2/6] Dispatch NOP shader (s_endpgm) + RELEASE_MEM 64-bit EOP fence. */
    PetraGpuDispatchAbi disp;
    memset(&disp, 0, sizeof disp);
    disp.shader_va = stage_mc_addr(STAGE_MEC_CODE_OFF + 0x000);
    disp.rsrc1     = COMPUTE_PGM_RSRC1_WGP_ORDERED;
    disp.local_x   = 32u; disp.local_y = 1u; disp.local_z = 1u;
    disp.grid_x    = 1u;  disp.grid_y  = 1u; disp.grid_z  = 1u;
    t0 = time_us();
    u64 f1 = 0;
    kmutex_lock(&s_gpu_mtx);
    int sub1 = mec0_submit_dispatch(&disp, 1, &f1);
    kmutex_unlock(&s_gpu_mtx);
    if (!sub1 || !mec0_wait_fence(f1, 500)) {
        kprintf("    [2/5] %s s_endpgm NOP dispatch: FAIL (fence=%llu exp=%llu)\n",
                s_regs.is_gfx11 ? "gfx1103" : "gfx1030", *fence_wb, f1);
        mec0_dump_fault("NOP_CS");
        return;
    }
    kprintf("    [2/5] %s s_endpgm wave32 dispatch + EOP fence: PASS (%llu us)\n",
            s_regs.is_gfx11 ? "gfx1103" : "gfx1030", time_us() - t0);
    if (s_regs.is_gfx11) {
        kprintf("    (RDNA 2 binary GEMV microbenchmarks skipped on GFX11; use vkdemo/d3d11demo for RDNA 3 shaders)\n");
        return;
    }

    /* [3/5] Dispatch gfx1030 Wave32 Global-Store shader (out[tid] = 0x50454F53 + tid)! */
    u64 out_mc = stage_mc_addr(STAGE_MEC_OUT_OFF);
    memset(&disp, 0, sizeof disp);
    disp.shader_va      = stage_mc_addr(STAGE_MEC_CODE_OFF + 0x100);
    disp.rsrc1          = COMPUTE_PGM_RSRC1_WGP_ORDERED;
    disp.rsrc2          = (2u << 1);                            /* USER_SGPR = 2 */
    disp.local_x        = 32u; disp.local_y = 1u; disp.local_z = 1u;
    disp.grid_x         = 1u;  disp.grid_y  = 1u; disp.grid_z  = 1u;
    disp.num_user_sgprs = 2u;
    disp.user_sgprs[0]  = (u32)out_mc;
    disp.user_sgprs[1]  = (u32)(out_mc >> 32);

    t0 = time_us();
    u64 f2 = 0;
    kmutex_lock(&s_gpu_mtx);
    int sub2 = mec0_submit_dispatch(&disp, 1, &f2);
    kmutex_unlock(&s_gpu_mtx);
    if (!sub2 || !mec0_wait_fence(f2, 500)) {
        kprintf("    [3/5] gfx1030 Wave32 Global-Store shader: FAIL (fence=%llu exp=%llu)\n", *fence_wb, f2);
        mec0_dump_fault("FILL_CS");
        return;
    }
    u64 dt_cs = time_us() - t0;
    amdgpu_hdp_invalidate();
    volatile u32 *out32 = (volatile u32 *)(s_stage_cpu + STAGE_MEC_OUT_OFF);
    u32 cbad = 0;
    for (u32 i = 0; i < 32u; i++)
        if (out32[i] != 0x50454F53u + i) cbad++;
    kprintf("    [3/5] gfx1030 Wave32 Global-Store (32 lanes): %s (bad=%u, %llu us, out[0]=%08x out[31]=%08x)\n",
            cbad == 0 ? "PASS" : "FAIL", cbad, dt_cs, out32[0], out32[31]);
    if (cbad) { mec0_dump_fault("FILL_BAD"); return; }

    /* [4/5] Multi-Workgroup FP32 Vector Add: C[i] = A[i] + B[i] (524,288 floats = 6 MB traffic, 16,384 waves). */
    const u32 va_n = 524288u;
    volatile u32 *va_a = (volatile u32 *)(s_stage_cpu + STAGE_SDMA_VSRC_OFF);
    volatile u32 *va_b = (volatile u32 *)(s_stage_cpu + STAGE_SDMA_VDST_OFF);
    volatile u32 *va_c = (volatile u32 *)(s_stage_cpu + STAGE_MEC_W_OFF);
    for (u32 i = 0; i < va_n; i++) {
        va_a[i] = u32_to_f32_bits((i & 1023u) + 1u);
        va_b[i] = u32_to_f32_bits(((i * 3u) & 1023u) + 1u);
        va_c[i] = 0u;
    }
    amdgpu_hdp_flush();

    u64 a_mc = stage_mc_addr(STAGE_SDMA_VSRC_OFF);
    u64 b_mc = stage_mc_addr(STAGE_SDMA_VDST_OFF);
    u64 c_mc = stage_mc_addr(STAGE_MEC_W_OFF);
    memset(&disp, 0, sizeof disp);
    disp.shader_va      = stage_mc_addr(STAGE_MEC_CODE_OFF + 0x200);
    disp.rsrc1          = COMPUTE_PGM_RSRC1_WGP_ORDERED;
    disp.rsrc2          = (6u << 1) | (1u << 7);                /* USER_SGPR=6 | TGID_X_EN */
    disp.local_x        = 32u; disp.local_y = 1u; disp.local_z = 1u;
    disp.grid_x         = va_n / 32u; disp.grid_y = 1u; disp.grid_z = 1u;
    disp.num_user_sgprs = 6u;
    disp.user_sgprs[0]  = (u32)a_mc; disp.user_sgprs[1] = (u32)(a_mc >> 32);
    disp.user_sgprs[2]  = (u32)b_mc; disp.user_sgprs[3] = (u32)(b_mc >> 32);
    disp.user_sgprs[4]  = (u32)c_mc; disp.user_sgprs[5] = (u32)(c_mc >> 32);

    t0 = time_us();
    u64 f3 = 0;
    kmutex_lock(&s_gpu_mtx);
    int sub3 = mec0_submit_dispatch(&disp, 1, &f3);
    kmutex_unlock(&s_gpu_mtx);
    if (!sub3 || !mec0_wait_fence(f3, 1000)) {
        kprintf("    [4/5] gfx1030 FP32 Vector Add (512K): FAIL (fence=%llu exp=%llu)\n", *fence_wb, f3);
        mec0_dump_fault("VADD_CS");
        return;
    }
    u64 dt_va = time_us() - t0;
    if (!dt_va) dt_va = 1;
    amdgpu_hdp_invalidate();
    u32 va_bad = 0, va_first = 0, va_got = 0;
    for (u32 i = 0; i < va_n; i++) {
        u32 exp = u32_to_f32_bits(((i & 1023u) + 1u) + (((i * 3u) & 1023u) + 1u));
        u32 got = va_c[i];
        if (got != exp) {
            if (!va_bad) { va_first = i; va_got = got; }
            va_bad++;
        }
    }
    u64 va_gbs10 = ((u64)va_n * 12ull * 10000000ull) / (dt_va * (1024ull * 1024ull * 1024ull));
    kprintf("    [4/5] gfx1030 FP32 Vector Add (512K, 16384 waves): %s (bad=%u, %llu us, %llu.%llu GB/s)\n",
            va_bad == 0 ? "PASS" : "FAIL", va_bad, dt_va, va_gbs10 / 10ull, va_gbs10 % 10ull);
    if (va_bad) {
        u32 exp = u32_to_f32_bits(((va_first & 1023u) + 1u) + (((va_first * 3u) & 1023u) + 1u));
        kprintf("          first bad @ %u: got=0x%08x exp=0x%08x\n", va_first, va_got, exp);
        return;
    }

    /* [5/5] Coalesced FP32 GEMV (LLM Decode MatVec): M=2048, K=1024 (8 MB weights, 16 iters = 128 MB). */
    const u32 gm = 2048u, gk = 1024u, giters = 16u;
    volatile u32 *gw = (volatile u32 *)(s_stage_cpu + STAGE_MEC_W_OFF);
    volatile u32 *gx = (volatile u32 *)(s_stage_cpu + STAGE_MEC_X_OFF);
    volatile u32 *gy = (volatile u32 *)(s_stage_cpu + STAGE_MEC_Y_OFF);
    for (u32 k = 0; k < gk; k++)
        gx[k] = u32_to_f32_bits((k & 3u) + 1u);
    for (u32 k = 0; k < gk; k++) {
        u32 row_off = k * gm;
        for (u32 m = 0; m < gm; m++)
            gw[row_off + m] = u32_to_f32_bits(((m + k) & 7u) + 1u);
    }
    for (u32 m = 0; m < gm; m++) gy[m] = 0u;
    amdgpu_hdp_flush();

    u64 w_mc = stage_mc_addr(STAGE_MEC_W_OFF);
    u64 x_mc = stage_mc_addr(STAGE_MEC_X_OFF);
    u64 y_mc = stage_mc_addr(STAGE_MEC_Y_OFF);
    u32 se_all = 0xFFFFFFFFu;
    u32 g_pgm[2]  = { (u32)(stage_mc_addr(STAGE_MEC_CODE_OFF + 0x300) >> 8),
                      (u32)(stage_mc_addr(STAGE_MEC_CODE_OFF + 0x300) >> 40) };
    u32 g_rsrc[2] = { (1u << 6) | COMPUTE_PGM_RSRC1_WGP_ORDERED,        /* SGPRS=1 (16 SGPRs) */
                      (8u << 1) | (1u << 7) };                          /* USER_SGPR=8 | TGID_X_EN */
    u32 g_rsrc3 = 0u, g_rlim = 0u;
    u32 g_nt[3] = { 32u, 1u, 1u };
    u32 g_ud[8] = { (u32)w_mc, (u32)(w_mc >> 32),
                    (u32)x_mc, (u32)(x_mc >> 32),
                    (u32)y_mc, (u32)(y_mc >> 32),
                    gk, gm * 4u };

    t0 = time_us();
    u64 f4 = 0;
    kmutex_lock(&s_gpu_mtx);
    int sp4 = mec0_ensure_space(160u);
    if (sp4) {
        f4 = ++s_mec_fence_seq;
        mec0_acquire_mem();
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE0, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE1, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE2, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE3, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_LO, g_pgm, 2);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_RSRC1, g_rsrc, 2);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_RSRC3, &g_rsrc3, 1);
        mec0_set_sh_reg(AMD_COMPUTE_RESOURCE_LIMITS, &g_rlim, 1);
        mec0_set_sh_reg(AMD_COMPUTE_NUM_THREAD_X, g_nt, 3);
        mec0_set_sh_reg(AMD_COMPUTE_USER_DATA_0, g_ud, 8);
        for (u32 it = 0; it < giters; it++) {
            mec0_push(PM4_TYPE3(PM4_OP_DISPATCH_DIRECT, 4u));
            mec0_push(gm / 32u); mec0_push(1u); mec0_push(1u);
            mec0_push(PM4_DISPATCH_INIT_WAVE32);
        }
        mec0_release_mem64(fence_mc, f4);
        mec0_commit();
        s_mec_static_init = 0;
    }
    kmutex_unlock(&s_gpu_mtx);

    if (!sp4 || !mec0_wait_fence(f4, 2000)) {
        kprintf("    [5/5] gfx1030 FP32 GEMV (2048x1024 x16): FAIL (fence=%llu exp=%llu)\n", *fence_wb, f4);
        mec0_dump_fault("GEMV_CS");
        return;
    }
    u64 dt_gv = time_us() - t0;
    if (!dt_gv) dt_gv = 1;
    amdgpu_hdp_invalidate();
    u32 gv_bad = 0, gv_first = 0, gv_got = 0, gv_exp = 0;
    for (u32 m = 0; m < gm; m++) {
        u32 acc = 0;
        for (u32 k = 0; k < gk; k++)
            acc += (((m + k) & 7u) + 1u) * ((k & 3u) + 1u);
        u32 exp = u32_to_f32_bits(acc);
        u32 got = gy[m];
        if (got != exp) {
            if (!gv_bad) { gv_first = m; gv_got = got; gv_exp = exp; }
            gv_bad++;
        }
    }
    u64 gv_bytes = (u64)gm * gk * 4ull * giters;
    u64 gv_gbs10 = (gv_bytes * 10000000ull) / (dt_gv * (1024ull * 1024ull * 1024ull));
    u64 gv_gf10  = ((u64)gm * gk * 2ull * giters * 10ull) / (dt_gv * 1000ull);
    kprintf("    [5/5] gfx1030 FP32 GEMV (2048x1024 x%u): %s (bad=%u, %llu us, %llu.%llu GB/s, %llu.%llu GFLOP/s)\n",
            giters, gv_bad == 0 ? "PASS" : "FAIL", gv_bad, dt_gv,
            gv_gbs10 / 10ull, gv_gbs10 % 10ull, gv_gf10 / 10ull, gv_gf10 % 10ull);
    if (gv_bad)
        kprintf("          first bad @ m=%u: got=0x%08x exp=0x%08x\n", gv_first, gv_got, gv_exp);

    /* [6/6] High-MLP Q8_0 Quantized GEMV (2x global_load_dwordx4 + 2x s_load_dwordx16): M=2048, K=1024 (x16). */
    const u32 qm = 2048u, qk = 1024u, qnb = qk / 32u, qiters = 16u;
    volatile u32 *qwqs = (volatile u32 *)(s_stage_cpu + STAGE_MEC_W_OFF);
    volatile u32 *qwsc = (volatile u32 *)(s_stage_cpu + STAGE_MEC_W_OFF + (2u << 20));
    for (u32 k = 0; k < qk; k++)
        gx[k] = u32_to_f32_bits((k & 3u) + 1u);
    for (u32 b = 0; b < qnb; b++) {
        for (u32 h = 0; h < 2u; h++) {
            u32 h_base = (b * 2u + h) * qm * 4u;
            for (u32 m = 0; m < qm; m++) {
                for (u32 q = 0; q < 4u; q++) {
                    u32 k0 = b * 32u + h * 16u + q * 4u;
                    u32 p0 = (u32)(u8)(i8)(((i32)((m + k0 + 0u) & 7u)) - 4);
                    u32 p1 = (u32)(u8)(i8)(((i32)((m + k0 + 1u) & 7u)) - 4);
                    u32 p2 = (u32)(u8)(i8)(((i32)((m + k0 + 2u) & 7u)) - 4);
                    u32 p3 = (u32)(u8)(i8)(((i32)((m + k0 + 3u) & 7u)) - 4);
                    qwqs[h_base + m * 4u + q] = p0 | (p1 << 8) | (p2 << 16) | (p3 << 24);
                }
            }
        }
        u32 sc_off = b * qm;
        for (u32 m = 0; m < qm; m++)
            qwsc[sc_off + m] = u32_to_f32_bits(((b + m) & 3u) + 1u);
    }
    for (u32 m = 0; m < qm; m++) gy[m] = 0u;
    amdgpu_hdp_flush();

    u64 qqs_mc = stage_mc_addr(STAGE_MEC_W_OFF);
    u64 qsc_mc = stage_mc_addr(STAGE_MEC_W_OFF + (2u << 20));
    u32 q_pgm[2]  = { (u32)(stage_mc_addr(STAGE_MEC_CODE_OFF + 0x400) >> 8),
                      (u32)(stage_mc_addr(STAGE_MEC_CODE_OFF + 0x400) >> 40) };
    u32 q_rsrc[2] = { (1u << 0) | (5u << 6) | COMPUTE_PGM_RSRC1_WGP_ORDERED,
                      (10u << 1) | (1u << 7) };                 /* VGPRS=16, SGPRS=48 */
    u32 q_ud[10]  = { (u32)qqs_mc, (u32)(qqs_mc >> 32),
                      (u32)qsc_mc, (u32)(qsc_mc >> 32),
                      (u32)x_mc,   (u32)(x_mc >> 32),
                      (u32)y_mc,   (u32)(y_mc >> 32),
                      qnb, qm * 4u };

    t0 = time_us();
    u64 f5 = 0;
    kmutex_lock(&s_gpu_mtx);
    int sp5 = mec0_ensure_space(160u);
    if (sp5) {
        f5 = ++s_mec_fence_seq;
        mec0_acquire_mem();
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE0, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE1, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE2, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_STATIC_SE3, &se_all, 1);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_LO, q_pgm, 2);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_RSRC1, q_rsrc, 2);
        mec0_set_sh_reg(AMD_COMPUTE_PGM_RSRC3, &g_rsrc3, 1);
        mec0_set_sh_reg(AMD_COMPUTE_RESOURCE_LIMITS, &g_rlim, 1);
        mec0_set_sh_reg(AMD_COMPUTE_NUM_THREAD_X, g_nt, 3);
        mec0_set_sh_reg(AMD_COMPUTE_USER_DATA_0, q_ud, 10);
        for (u32 it = 0; it < qiters; it++) {
            mec0_push(PM4_TYPE3(PM4_OP_DISPATCH_DIRECT, 4u));
            mec0_push(qm / 32u); mec0_push(1u); mec0_push(1u);
            mec0_push(PM4_DISPATCH_INIT_WAVE32);
        }
        mec0_release_mem64(fence_mc, f5);
        mec0_commit();
        s_mec_static_init = 0;
    }
    kmutex_unlock(&s_gpu_mtx);

    if (!sp5 || !mec0_wait_fence(f5, 2000)) {
        kprintf("    [6/6] gfx1030 Q8_0 GEMV (2048x1024 x16): FAIL (fence=%llu exp=%llu)\n", *fence_wb, f5);
        mec0_dump_fault("Q8_CS");
        return;
    }
    u64 dt_q8 = time_us() - t0;
    if (!dt_q8) dt_q8 = 1;
    amdgpu_hdp_invalidate();
    u32 q8_bad = 0, q8_first = 0, q8_got = 0, q8_exp = 0;
    for (u32 m = 0; m < qm; m++) {
        i32 acc = 0;
        for (u32 b = 0; b < qnb; b++) {
            i32 bsum = 0;
            for (u32 j = 0; j < 32u; j++) {
                u32 k = b * 32u + j;
                i32 wv = (i32)((m + k) & 7u) - 4;
                i32 xv = (i32)((k & 3u) + 1u);
                bsum += wv * xv;
            }
            i32 dv = (i32)(((b + m) & 3u) + 1u);
            acc += bsum * dv;
        }
        u32 exp = i32_to_f32_bits(acc);
        u32 got = gy[m];
        if (got != exp) {
            if (!q8_bad) { q8_first = m; q8_got = got; q8_exp = exp; }
            q8_bad++;
        }
    }
    u64 q8_bytes = ((u64)qm * qk + (u64)qm * qnb * 4ull) * qiters;
    u64 q8_gbs10 = (q8_bytes * 10000000ull) / (dt_q8 * (1024ull * 1024ull * 1024ull));
    u64 q8_gf10  = ((u64)qm * qk * 2ull * qiters * 10ull) / (dt_q8 * 1000ull);
    kprintf("    [6/6] gfx1030 Q8_0 GEMV (2048x1024 x%u): %s (bad=%u, %llu us, %llu.%llu GB/s, %llu.%llu GFLOP/s)\n",
            qiters, q8_bad == 0 ? "PASS" : "FAIL", q8_bad, dt_q8,
            q8_gbs10 / 10ull, q8_gbs10 % 10ull, q8_gf10 / 10ull, q8_gf10 % 10ull);
    if (q8_bad)
        kprintf("          first bad @ m=%u: got=0x%08x exp=0x%08x\n", q8_first, q8_got, q8_exp);
}
#endif /* AMDGPU_DIAG */

/* ------------------------------------------- Stage 5: Live GFX0 Graphics Ring (PFP/ME/CE) */

static void gfx0_push(u32 dw)
{
    volatile u32 *ring = (volatile u32 *)(s_stage_cpu + STAGE_GFX_RING_OFF);
    ring[s_gfx_wptr & STAGE_GFX_RING_MASK] = dw;
    s_gfx_wptr++;
}

static void gfx0_commit(void)
{
    while (s_gfx_wptr & 0xFFu) gfx0_push(PM4_NOP_SINGLE_DW);
    volatile u64 *wptr_wb = (volatile u64 *)(s_stage_cpu + STAGE_GFX_WB_OFF + 0x40);
    _mm_sfence();
    *wptr_wb = s_gfx_wptr;                      /* GFX10 GFX0 WPTR is in dwords */
    amdgpu_hdp_flush();
    amdgpu_write_doorbell64(AMD_DB_GFX0_IDX, s_gfx_wptr);
    s_gfx_committed = s_gfx_wptr;
}

static void gfx0_acquire_mem(void)
{
    u32 gcr_cntl = GCR_CNTL_GL2_WB | GCR_CNTL_GL2_INV | GCR_CNTL_GL1_INV |
                   GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV | GCR_CNTL_GLI_INV_ALL |
                   GCR_CNTL_GLM_WB | GCR_CNTL_GLM_INV;
    gfx0_push(PM4_TYPE3(PM4_OP_ACQUIRE_MEM, 7u));
    gfx0_push(0u);
    gfx0_push(0xFFFFFFFFu);
    gfx0_push(0x00FFFFFFu);
    gfx0_push(0u);
    gfx0_push(0u);
    gfx0_push(10u);
    gfx0_push(gcr_cntl);
}

static void gfx0_release_mem64(u64 dst_mc, u64 seq)
{
    /* GFX10.3 RELEASE_MEM: CACHE_FLUSH_AND_INV_TS_EVENT (0x14), EOP (5),
       GL2_WB | GLM_WB | GLM_INV | GCR_SEQ | CACHE_POLICY(3), 64-bit imm write. */
    u32 dw1 = 0x14u | (5u << 8) | (1u << 12) | (1u << 13) | (1u << 21) | (1u << 22) | (3u << 25);
    u32 dw2 = (2u << 29);
    gfx0_push(PM4_TYPE3(PM4_OP_RELEASE_MEM, 7u));
    gfx0_push(dw1);
    gfx0_push(dw2);
    gfx0_push((u32)(dst_mc & ~7ull));
    gfx0_push((u32)(dst_mc >> 32));
    gfx0_push((u32)seq);
    gfx0_push((u32)(seq >> 32));
    gfx0_push(0u);
}

static int gfx0_ensure_space_ex(u32 need_dw, int mark_fail)
{
    if (s_gfx_failed || need_dw + 512u >= STAGE_GFX_RING_DW)
        return 0;

    u32 wptr_mod = (u32)(s_gfx_wptr & STAGE_GFX_RING_MASK);
    u32 used = (wptr_mod - s_gfx_rptr_cached) & STAGE_GFX_RING_MASK;
    if (used + need_dw + 512u < STAGE_GFX_RING_DW)
        return 1;

    volatile u32 *rptr_wb = (volatile u32 *)(s_stage_cpu + STAGE_GFX_WB_OFF + 0x00);
    u64 t0 = time_us();
    for (;;) {
        amdgpu_hdp_invalidate();
        s_gfx_rptr_cached = *rptr_wb & STAGE_GFX_RING_MASK;
        wptr_mod = (u32)(s_gfx_wptr & STAGE_GFX_RING_MASK);
        used = (wptr_mod - s_gfx_rptr_cached) & STAGE_GFX_RING_MASK;
        if (used + need_dw + 512u < STAGE_GFX_RING_DW)
            return 1;
        if (s_gfx_wptr != s_gfx_committed)
            gfx0_commit();
        u64 dt = time_us() - t0;
        if (dt >= 5000000ull) {
            kprintf("amdgpu: gfx0_ensure_space(%u dw) timeout (wptr=%llu rptr=%u, mark_fail=%d)\n",
                    need_dw, s_gfx_wptr, s_gfx_rptr_cached, mark_fail);
            if (mark_fail) {
                gfx0_dump_hang("GFX0_SPACE");
                ring_mark_failed(&s_gfx_failed, "GFX0", "ring space timeout");
            }
            return 0;
        }
        if (dt < 1000ull) {
            _mm_pause();
        } else {
            if (g_proc && g_proc->killed) return 0;
            if (!sched_is_idle()) sched_sleep(&s_gfx_wptr, 1);
            else udelay(100);
        }
    }
}

#if AMDGPU_DIAG
static int gfx0_ensure_space(u32 need_dw)
{
    return gfx0_ensure_space_ex(need_dw, 1);
}
#endif

/* Emit a fresh EOP RELEASE_MEM fence with GL2 WB+INV on GFX0 (caller holds s_gpu_mtx).
   Returns the new fence seq, or 0 if GFX0 is unavailable/failed/full. */
u64 gfx0_emit_barrier_fence(void)
{
    if (!s_gfx_ready || s_gfx_failed)
        return 0;
    if (!gfx0_ensure_space_ex(16u, 0))
        return 0;
    u64 seq = ++s_gfx_fence_seq;
    u64 fence_mc = s_host_fence_gva
        ? (s_host_fence_gva + PETRAGPU_FENCE_GFX_OFF)
        : stage_mc_addr(STAGE_GFX_WB_OFF + 0xC0);
    /* CACHE_FLUSH_AND_INV_TS_EVENT (0x14), EOP (5), GLM_WB|GLM_INV|GL2_INV|GL2_WB|GCR_SEQ */
    u32 dw1 = 0x14u | (5u << 8) | (1u << 12) | (1u << 13) | (1u << 20) | (1u << 21) | (1u << 22) | (3u << 25);
    u32 dw2 = (2u << 29);
    gfx0_push(PM4_TYPE3(PM4_OP_RELEASE_MEM, 7u));
    gfx0_push(dw1);
    gfx0_push(dw2);
    gfx0_push((u32)(fence_mc & ~7ull));
    gfx0_push((u32)(fence_mc >> 32));
    gfx0_push((u32)seq);
    gfx0_push((u32)(seq >> 32));
    gfx0_push(0u);
    gfx0_commit();
    return seq;
}

static void gfx0_dump_cpg(const char *tag)
{
    kprintf("    [%s] GFX_ERR=0x%08x FATAL=0x%08x UTCL1_ERR=0x%08x UTCL1_ST=0x%08x\n",
            tag, ip_r32(HWID_GC, 0, GC_CP_GFX_ERROR), ip_r32(HWID_GC, 0, GC_CP_FATAL_ERROR),
            ip_r32(HWID_GC, 0, GC_CPG_UTCL1_ERROR), ip_r32(HWID_GC, 0, GC_CP_UTCL1_STATUS));
    kprintf("    [%s] PC: PFP=0x%08x ME=0x%08x CE=0x%08x | HDR: PFP=0x%08x ME=0x%08x CE=0x%08x\n",
            tag, ip_r32(HWID_GC, 0, GC_CP_PFP_UCODE_PC), ip_r32(HWID_GC, 0, GC_CP_ME_UCODE_PC),
            ip_r32(HWID_GC, 0, GC_CP_CE_UCODE_PC), ip_r32(HWID_GC, 0, GC_CP_PFP_HEADER_DUMP),
            ip_r32(HWID_GC, 0, GC_CP_ME_HEADER_DUMP), ip_r32(HWID_GC, 0, GC_CP_CE_HEADER_DUMP));
    kprintf("    [%s] HQD: ACT=%u BASE=0x%08x_%08x RPTR=0x%x WPTR=0x%x MQD=0x%08x_%08x\n",
            tag, ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_ACTIVE),
            ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_BASE_HI), ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_BASE),
            ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_RPTR), ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_WPTR),
            ip_r32(HWID_GC, 0, GC_CP_GFX_MQD_BASE_ADDR_HI), ip_r32(HWID_GC, 0, GC_CP_GFX_MQD_BASE_ADDR));
    kprintf("    [%s] RB0_BASE=0x%08x_%08x ME_CNTL=0x%08x PG=0x%08x VM_FAULT=0x%08x\n",
            tag, ip_r32(HWID_GC, 0, GC_CP_RB0_BASE_HI), ip_r32(HWID_GC, 0, GC_CP_RB0_BASE),
            ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl),
            ip_r32(HWID_GC, 1, GC_RLC_PG_CNTL),
            ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS));
}

void gfx0_dump_hang(const char *tag)
{
    PetraGpuVmFaultAbi flt;
    amdgpu_query_vm_fault(&flt, 0);
    kprintf("    [%s] RB0_RPTR=0x%x RB0_WPTR=0x%x ACTIVE=0x%x ME_CNTL=0x%08x\n",
            tag, ip_r32(HWID_GC, 0, GC_CP_RB0_RPTR),
            ip_r32(HWID_GC, 0, GC_CP_RB0_WPTR),
            ip_r32(HWID_GC, 0, GC_CP_RB_ACTIVE),
            ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl));
    kprintf("    [%s] GRBM=0x%08x GRBM2=0x%08x CP_STAT=0x%08x BUSY=0x%08x\n",
            tag, ip_r32(HWID_GC, 0, GC_GRBM_STATUS),
            ip_r32(HWID_GC, 0, GC_GRBM_STATUS2),
            ip_r32(HWID_GC, 0, GC_CP_STAT),
            ip_r32(HWID_GC, 0, GC_CP_BUSY_STAT));
    kprintf("    [%s] STALL1=0x%08x STALL2=0x%08x STALL3=0x%08x IB1=0x%08x_%08x sz=0x%x\n",
            tag, ip_r32(HWID_GC, 0, GC_CP_STALLED_STAT1),
            ip_r32(HWID_GC, 0, GC_CP_STALLED_STAT2),
            ip_r32(HWID_GC, 0, GC_CP_STALLED_STAT3),
            ip_r32(HWID_GC, 1, GC_CP_IB1_BASE_HI),
            ip_r32(HWID_GC, 1, GC_CP_IB1_BASE_LO),
            ip_r32(HWID_GC, 1, GC_CP_IB1_BUFSZ));
    kprintf("    [%s] VM_FAULT status=0x%08x vmid=%u addr=0x%012llx\n",
            tag, flt.status, flt.vmid, flt.fault_addr);
    gfx0_dump_cpg(tag);
}

int gfx0_wait_fence_ex(u64 expect, u32 timeout_ms, int ignore_killed, int mark_fail)
{
    volatile u64 *wb = s_host_fence_va
        ? (volatile u64 *)((volatile u8 *)s_host_fence_va + PETRAGPU_FENCE_GFX_OFF)
        : (volatile u64 *)(s_stage_cpu + STAGE_GFX_WB_OFF + 0xC0);
    int is_host = (s_host_fence_va != NULL);

    if (is_host) _mm_lfence();
    else amdgpu_hdp_invalidate();
    if (*wb >= expect) return 1;
    if (s_gfx_failed) return 0;
    if (timeout_ms == 0u) {
        if (mark_fail) {
            gfx0_dump_hang("GFX0_WAIT");
            ring_mark_failed(&s_gfx_failed, "GFX0", "fence wait timeout");
        }
        return 0;
    }

    u64 t0 = time_us();
    u64 limit_us = (u64)timeout_ms * 1000ull;

    /* For host-RAM fences, release BKL during the short spin + sub-millisecond poll
       (up to 1 ms) so other CPUs run freely and 0.5-1 ms completions avoid a 1 ms tick. */
    if (is_host) {
        u64 spin_lim = (limit_us < 1000ull) ? limit_us : 1000ull;
        int held = bkl_held();
        if (held) {
            bkl_unlock();
            _enable();
        }
        int done = 0;
        for (;;) {
            _mm_lfence();
            if (*wb >= expect) { done = 1; break; }
            if (s_gfx_failed) break;
            u64 dt = time_us() - t0;
            if (dt >= spin_lim) break;
            if (dt < 100ull) _mm_pause();
            else if (dt < 500ull) udelay(5);
            else udelay(50);
        }
        if (held) {
            _disable();
            bkl_lock();
        }
        if (done) return 1;
        if (s_gfx_failed) return 0;
    }

    for (;;) {
        if (is_host) _mm_lfence();
        else amdgpu_hdp_invalidate();
        if (*wb >= expect) return 1;
        if (s_gfx_failed) return 0;
        u64 dt = time_us() - t0;
        if (dt >= limit_us) {
            if (mark_fail) {
                gfx0_dump_hang("GFX0_WAIT");
                ring_mark_failed(&s_gfx_failed, "GFX0", "fence wait timeout");
            }
            return 0;
        }
        if (!is_host && dt < 1000ull) {
            _mm_pause();
        } else {
            if (!ignore_killed && g_proc && g_proc->killed) return 0;
            if (!sched_is_idle()) {
                sched_sleep(&s_gfx_fence_seq, 1);
            } else if (bkl_held()) {
                bkl_unlock();
                _enable();
                udelay(100);
                _disable();
                bkl_lock();
            } else {
                udelay(100);
            }
        }
    }
}

int gfx0_wait_fence(u64 expect, u32 timeout_ms)
{
    return gfx0_wait_fence_ex(expect, timeout_ms, 0, 1);
}

/* Golden register settings for Sienna Cichlid (GC 10.3.0), derived from
 * Linux drivers/gpu/drm/amd/amdgpu/gfx_v10_0.c (MIT License).
 * Copyright 2019 Advanced Micro Devices, Inc. (see THIRD_PARTY_NOTICES.md). */
static void gfx0_init_golden_registers(void)
{
    static const struct { u8 base; u32 off, mask, val; } k_golden[] = {
        { 1, 0x507Cu, 0x78000000u, 0x78000100u }, /* CGTT_SPI_CS_CLK_CTRL */
        { 1, 0x507Du, 0xFF7F0FFFu, 0x78000100u }, /* CGTT_SPI_PS_CLK_CTRL */
        { 1, 0x507Au, 0xFF7F0FFFu, 0x30000100u }, /* CGTT_SPI_RA0_CLK_CTRL */
        { 1, 0x507Bu, 0xFF7F0FFFu, 0x7E000100u }, /* CGTT_SPI_RA1_CLK_CTRL */
        { 0, 0x1F53u, 0x0007FFFFu, 0x0000C000u }, /* CPF_GCR_CNTL */
        { 0, 0x13AEu, 0xFFFFFFFFu, 0x00000280u }, /* DB_DEBUG3 */
        { 0, 0x13AFu, 0xFFFFFFFFu, 0x00800000u }, /* DB_DEBUG4 */
        { 0, 0x13BFu, 0x7FFF0F1Fu, 0x00B80000u }, /* DB_EXCEPTION_CONTROL */
        { 0, 0x189Bu, 0xFFFFFFFFu, 0x10100100u }, /* GCEA_SDP_TAG_RESERVE0 */
        { 0, 0x189Cu, 0xFFFFFFFFu, 0x17000088u }, /* GCEA_SDP_TAG_RESERVE1 */
        { 0, 0x1580u, 0x1FF1FFFFu, 0x00000500u }, /* GCR_GENERAL_CNTL */
        { 0, 0x16F3u, 0xFF000000u, 0xFF008080u }, /* GCUTCL2_CGTT_CLK_CTRL */
        { 0, 0x15DBu, 0xFF000000u, 0xFF008080u }, /* GCVM_L2_CGTT_CLK_CTRL */
        { 0, 0x0FE5u, 0x003FFFFFu, 0x00280400u }, /* GE_PC_CNTL */
        { 1, 0x2E21u, 0xFFFFFFFFu, 0xFFFFFFCFu }, /* GL2A_ADDR_MATCH_MASK */
        { 1, 0x2E03u, 0xFFFFFFFFu, 0xFFFFFFCFu }, /* GL2C_ADDR_MATCH_MASK */
        { 1, 0x2E08u, 0xFF8FFF0Fu, 0x580F1008u }, /* GL2C_CM_CTRL1 */
        { 1, 0x2E0Cu, 0xF7FFFFFFu, 0x10F80988u }, /* GL2C_CTRL3 */
        { 0, 0x10A2u, 0x00000020u, 0x00000020u }, /* LDS_CONFIG */
        { 0, 0x1025u, 0xF17FFFFFu, 0x01200007u }, /* PA_CL_ENHANCE */
        { 0, 0x1070u, 0xFFFFFFFFu, 0x00000800u }, /* PA_SC_BINNER_TIMEOUT_COUNTER */
        { 0, 0x107Cu, 0xFFFFFFBFu, 0x00000820u }, /* PA_SC_ENHANCE_2 */
        { 0, 0x11EFu, 0xFFFFFFFFu, 0x00070104u }, /* SPI_CONFIG_CNTL_1 */
        { 0, 0x10A0u, 0xE07DF47Fu, 0x00180070u }, /* SQ_CONFIG */
        { 0, 0x11B8u, 0x00010000u, 0x00010020u }, /* SX_DEBUG_1 */
        { 0, 0x12E2u, 0xFFF7FFFFu, 0x01030000u }, /* TA_CNTL_AUX */
        { 0, 0x1588u, 0xFFBFFFFFu, 0x00A00000u }, /* UTCL1_CTRL */
    };
    for (u32 i = 0; i < ARRAY_LEN(k_golden); i++) {
        u32 v = ip_r32(HWID_GC, k_golden[i].base, k_golden[i].off);
        v = (v & ~k_golden[i].mask) | (k_golden[i].val & k_golden[i].mask);
        ip_w32(HWID_GC, k_golden[i].base, k_golden[i].off, v);
    }
    for (u32 i = 0; i < 16u; i++) {
        u32 v = ip_r32(HWID_GC, 1, 0x39C0u + i);
        ip_w32(HWID_GC, 1, 0x39C0u + i, v & ~0xF0F001FFu);
    }
}

/* Linux 6.12 gfx_v10_0_init_grbm_cam for Sienna Cichlid (GC 10.3.0). */
static void gfx0_init_grbm_cam(void)
{
    static const struct { u8 ab, bb; u32 ao, bo; } k_cam[] = {
        { 1, 0, 0x224Eu, 0x0FC3u }, /* VGT_TF_RING_SIZE_UMD       -> VGT_TF_RING_SIZE */
        { 1, 0, 0x2250u, 0x0FC5u }, /* VGT_TF_MEMORY_BASE_UMD     -> VGT_TF_MEMORY_BASE */
        { 1, 0, 0x2261u, 0x0FC6u }, /* VGT_TF_MEMORY_BASE_HI_UMD  -> VGT_TF_MEMORY_BASE_HI */
        { 1, 0, 0x224Fu, 0x0FC4u }, /* VGT_HS_OFFCHIP_PARAM_UMD   -> VGT_HS_OFFCHIP_PARAM */
        { 1, 0, 0x2240u, 0x0FC1u }, /* VGT_ESGS_RING_SIZE_UMD     -> VGT_ESGS_RING_SIZE */
        { 1, 0, 0x2241u, 0x0FC2u }, /* VGT_GSVS_RING_SIZE_UMD     -> VGT_GSVS_RING_SIZE */
        { 1, 0, 0x2440u, 0x11ECu }, /* SPI_CONFIG_CNTL_REMAP      -> SPI_CONFIG_CNTL */
    };
    ip_w32(HWID_GC, 1, GC_GRBM_CAM_INDEX, 0u);
    for (u32 i = 0; i < ARRAY_LEN(k_cam); i++) {
        u32 a_abs = 0, b_abs = 0;
        if (ip_reg(HWID_GC, 0, k_cam[i].ab, k_cam[i].ao, &a_abs) &&
            ip_reg(HWID_GC, 0, k_cam[i].bb, k_cam[i].bo, &b_abs)) {
            u32 data = (a_abs & 0xFFFFu) | ((b_abs & 0xFFFFu) << 16);
            ip_w32(HWID_GC, 1, GC_GRBM_CAM_DATA_UPPER, 0u);
            ip_w32(HWID_GC, 1, GC_GRBM_CAM_DATA, data);
        }
    }
}

/* Golden register settings for Phoenix / 780M (GC 11.0.1), derived from
 * Linux drivers/gpu/drm/amd/amdgpu/gfx_v11_0.c (MIT License).
 * Copyright 2021 Advanced Micro Devices, Inc. (see THIRD_PARTY_NOTICES.md). */
static void gfx11_init_golden_registers(void)
{
    static const struct { u8 base; u32 off, mask, val; } k_golden11[] = {
        { 1, 0x5087u, 0x9FFF8FFFu, 0x00000010u }, /* CGTT_GS_NGG_CLK_CTRL */
        { 0, 0x1F53u, 0x0007FFFFu, 0x0000C200u }, /* CPF_GCR_CNTL */
        { 1, 0x2E0Cu, 0xFFFF001Bu, 0x00F01988u }, /* GL2C_CTRL3 */
        { 0, 0x1025u, 0xF0FFFFFFu, 0x00880007u }, /* PA_CL_ENHANCE */
        { 1, 0x0944u, 0xFFFFFFFDu, 0x00000008u }, /* PA_SC_ENHANCE_3 */
        { 1, 0x0960u, 0xFFF891FFu, 0x55480100u }, /* PA_SC_VRS_SURFACE_CNTL_1 */
        { 0, 0x12E2u, 0xF7F7FFFFu, 0x01030000u }, /* TA_CNTL_AUX */
        { 1, 0x19A3u, 0xFCFFFFFFu, 0x0000000Au }, /* TCP_CNTL2 */
        { 1, 0x19A2u, 0x20000000u, 0x20000000u }, /* TCP_CNTL (gc_11_0) */
    };
    for (u32 i = 0; i < ARRAY_LEN(k_golden11); i++) {
        u32 v = ip_r32(HWID_GC, k_golden11[i].base, k_golden11[i].off);
        v = (v & ~k_golden11[i].mask) | (k_golden11[i].val & k_golden11[i].mask);
        ip_w32(HWID_GC, k_golden11[i].base, k_golden11[i].off, v);
    }
}

/* Linux 6.12 gfx_v11_0_config_gfx_rs64: program RS64 PFP/ME/MEC start addresses
 * and pulse pipe resets after PSP RLC autoload completes. */
static void gfx11_config_rs64(void)
{
    if (!s_rs64_pfp_start || !s_rs64_me_start || !s_rs64_mec_start)
        return;

    for (u32 pipe = 0; pipe < 2u; pipe++) {
        grbm_select(0, pipe, 0, 0);
        u32 lo = (u32)s_rs64_pfp_start;
        u32 hi = (u32)(s_rs64_pfp_start >> 32);
        ip_w32(HWID_GC, 0, GC11_CP_PFP_PRGRM_START,    (hi << 30) | (lo >> 2));
        ip_w32(HWID_GC, 0, GC11_CP_PFP_PRGRM_START_HI, hi >> 2);
    }
    grbm_select(0, 0, 0, 0);
    u32 me = ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl);
    ip_w32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl, me | CP_ME_CNTL_PFP_PIPE_RESET);
    ip_w32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl, me & ~CP_ME_CNTL_PFP_PIPE_RESET);

    for (u32 pipe = 0; pipe < 2u; pipe++) {
        grbm_select(0, pipe, 0, 0);
        u32 lo = (u32)s_rs64_me_start;
        u32 hi = (u32)(s_rs64_me_start >> 32);
        ip_w32(HWID_GC, 0, GC11_CP_ME_PRGRM_START,    (hi << 30) | (lo >> 2));
        ip_w32(HWID_GC, 0, GC11_CP_ME_PRGRM_START_HI, hi >> 2);
    }
    grbm_select(0, 0, 0, 0);
    me = ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl);
    ip_w32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl, me | CP_ME_CNTL_ME_PIPE_RESET);
    ip_w32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl, me & ~CP_ME_CNTL_ME_PIPE_RESET);

    for (u32 pipe = 0; pipe < 4u; pipe++) {
        grbm_select(1, pipe, 0, 0);
        u32 lo = (u32)s_rs64_mec_start;
        u32 hi = (u32)(s_rs64_mec_start >> 32);
        ip_w32(HWID_GC, 1, GC11_CP_MEC_RS64_START,    (hi << 30) | (lo >> 2));
        ip_w32(HWID_GC, 1, GC11_CP_MEC_RS64_START_HI, hi >> 2);
    }
    grbm_select(0, 0, 0, 0);
    u32 rs = ip_r32(HWID_GC, 1, GC11_CP_MEC_RS64_CNTL);
    ip_w32(HWID_GC, 1, GC11_CP_MEC_RS64_CNTL, rs | CP_MEC_RS64_PIPES_RESET);
    ip_w32(HWID_GC, 1, GC11_CP_MEC_RS64_CNTL, rs & ~CP_MEC_RS64_PIPES_RESET);
}

/* Linux 6.12 gfx_v10_0_init_gfx_vm / gfx_v11_0_init_compute_vmid SH_MEM setup. */
static void gfx0_init_sh_mem(void)
{
    /* ADDRESS_MODE_64(0) | ALIGNMENT_MODE_UNALIGNED(3<<2) | RETRY_ALL(0<<12) | PREFETCH(3<<14) */
    const u32 sh_cfg = 0x0000C00Cu;
    for (u32 vmid = 0; vmid < 16u; vmid++) {
        grbm_select(0, 0, 0, vmid);
        ip_w32(HWID_GC, s_regs.sh_mem_config_base, s_regs.sh_mem_config, sh_cfg);
        if (vmid >= 1u && vmid < 8u)
            ip_w32(HWID_GC, s_regs.sh_mem_bases_base, s_regs.sh_mem_bases, 0x20001000u);
        else if (vmid >= 8u)
            ip_w32(HWID_GC, s_regs.sh_mem_bases_base, s_regs.sh_mem_bases, 0x60006000u);
    }
    grbm_select(0, 0, 0, 0);
}

static void gfx0_select_se_sh(u32 se, u32 sa, u32 inst)
{
    u32 d = 0;
    d |= (inst == 0xFFFFFFFFu) ? (1u << 30) : (inst & 0xFFu);
    d |= (sa   == 0xFFFFFFFFu) ? (1u << 29) : ((sa & 0xFFu) << 8);
    d |= (se   == 0xFFFFFFFFu) ? (1u << 31) : ((se & 0xFFu) << 16);
    ip_w32(HWID_GC, 1, GC_GRBM_GFX_INDEX, d);
}

/* Linux 6.12 gfx_v10_0_get_csb_buffer / gfx_v11_0_get_csb_buffer. */
static u32 gfx0_build_csb(volatile u32 *buf)
{
    const Gfx10CsExtent *exts = s_regs.is_gfx11 ? k_gfx11_cs_extents : k_gfx10_cs_extents;
    const u32 cap_dw = 4096u / 4u;
    u32 n = 0;
    buf[n++] = PM4_TYPE3(PM4_OP_PREAMBLE_CNTL, 1u);
    buf[n++] = PM4_PREAMBLE_BEGIN_CLEAR_STATE;
    buf[n++] = PM4_TYPE3(PM4_OP_CONTEXT_CONTROL, 2u);
    buf[n++] = 0x80000000u;
    buf[n++] = 0x80000000u;
    for (u32 e = 0; exts[e].extent != NULL; e++) {
        u32 cnt = exts[e].reg_count;
        if (n + cnt + 2u + 7u > cap_dw) break;
        buf[n++] = PM4_TYPE3(PM4_OP_SET_CONTEXT_REG, cnt + 1u);
        buf[n++] = exts[e].reg_index - PM4_SET_CONTEXT_REG_START;
        for (u32 i = 0; i < cnt; i++)
            buf[n++] = exts[e].extent[i];
    }
    u32 steer_abs = 0;
    ip_reg(HWID_GC, 0, 1, GC_PA_SC_TILE_STEER_OV, &steer_abs);
    buf[n++] = PM4_TYPE3(PM4_OP_SET_CONTEXT_REG, 2u);
    buf[n++] = steer_abs - PM4_SET_CONTEXT_REG_START;
    buf[n++] = 0u;                              /* pa_sc_tile_steering_override = 0 */
    buf[n++] = PM4_TYPE3(PM4_OP_PREAMBLE_CNTL, 1u);
    buf[n++] = PM4_PREAMBLE_END_CLEAR_STATE;
    buf[n++] = PM4_TYPE3(PM4_OP_CLEAR_STATE, 1u);
    buf[n++] = 0u;
    return n;
}

void amdgpu_query_hw_info(PetraGpuHwInfoAbi *out)
{
    memset(out, 0, sizeof *out);
    out->size = sizeof *out;

    AmdGpuInfo info;
    int found = amdgpu_probe(&info);
    if (found && info.is_phoenix) {
        out->num_se = 1u;
        out->num_sa_per_se = 2u;
        out->max_cu_per_sh = 6u;
        out->max_engine_clk_khz = 2700000u;
        out->max_memory_clk_khz = 2800000u;
        out->l2_cache_size = 2u << 20;
        out->l3_cache_size_mb = 0u;
        out->gc_ip_ver = PETRAGPU_IP_VER(info.gc_major ? info.gc_major : 11u,
                                         info.gc_minor,
                                         info.gc_rev ? info.gc_rev : 1u);
    } else {
        out->num_se = 4u;
        out->num_sa_per_se = 2u;
        out->max_cu_per_sh = 10u;
        out->max_engine_clk_khz = 2250000u;
        out->max_memory_clk_khz = 1000000u;
        out->l2_cache_size = 4u << 20;
        out->l3_cache_size_mb = 128u;
        out->gc_ip_ver = PETRAGPU_IP_VER(10u, 3u, 0u);
    }

    if (found) {
        out->vendor_id = info.pci.vendor;
        out->device_id = info.pci.device;
        out->pci_bus   = info.pci.bus;
        out->pci_dev   = info.pci.dev;
        out->pci_func  = info.pci.fn;
        out->pci_rev   = (u16)(pci_read32(&info.pci, 0x08u) & 0xFFu);
        out->vram_size = s_vram_total_bytes ? s_vram_total_bytes : info.vram_size;
        out->vram_vis_size = (info.vram_size > (128ull << 20)) ? (info.vram_size - (128ull << 20)) : 0;
        out->gart_size = s_gart_size ? s_gart_size : (512ull << 20);
        out->vram_base_va = s_fb_start;
    } else {
        out->vendor_id = PCI_VENDOR_AMD;
        out->device_id = PCI_DEV_NAVI21_XTX;
        out->vram_size = 16ull << 30;
        out->vram_vis_size = 128ull << 20;
        out->gart_size = 512ull << 20;
    }

    if (s_mmio && found && info.present && info.is_supported) {
        out->live = 1u;
        out->gb_addr_config = ip_r32(HWID_GC, 0, GC_GB_ADDR_CONFIG);
        out->rb_backend_disable = ip_r32(HWID_GC, 0, GC_CC_RB_BACKEND_DISABLE);
        out->user_rb_backend_disable = ip_r32(HWID_GC, s_regs.user_rb_dis_base, s_regs.user_rb_dis);
        u32 nwgp = out->max_cu_per_sh / 2u;
        u32 wgp_mask = (1u << nwgp) - 1u;
        for (u32 se = 0; se < out->num_se && se < 4u; se++) {
            for (u32 sa = 0; sa < out->num_sa_per_se && sa < 2u; sa++) {
                gfx0_select_se_sh(se, sa, 0xFFFFFFFFu);
                u32 efuse = (ip_r32(HWID_GC, 0, GC_CC_GC_SHADER_ARRAY_CFG) >> 16) & 0xFFFFu;
                u32 vbios = (ip_r32(HWID_GC, s_regs.user_sa_cfg_base, s_regs.user_sa_cfg) >> 16) & 0xFFFFu;
                u32 inactive_wgp = efuse | vbios | ~wgp_mask;
                u32 active_wgp = (~inactive_wgp) & wgp_mask;
                u32 cu_mask = 0;
                for (u32 w = 0; w < nwgp; w++)
                    if (active_wgp & (1u << w))
                        cu_mask |= (3u << (w * 2u));
                out->cu_bitmap[se][sa] = cu_mask;
            }
        }
        gfx0_select_se_sh(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    } else if (found && info.is_phoenix) {
        out->gb_addr_config = 0x00000042u;
        u32 def_cu = (info.gc_rev == 4u) ? 0x03u : 0x3Fu;
        out->cu_bitmap[0][0] = def_cu;
        out->cu_bitmap[0][1] = def_cu;
    } else {
        /* Safe Navi 21 defaults for offline/QEMU simulation (matches RX 6900 XT). */
        out->gb_addr_config = 0x00000444u;
        for (u32 se = 0; se < 4u; se++)
            for (u32 sa = 0; sa < 2u; sa++)
                out->cu_bitmap[se][sa] = 0x3FFu;
    }
}

static int s_gc_common_ready;
static int s_cpg_idle;
static u32 s_csb_dw;

int amdgpu_gc_common_init(void)
{
    if (s_gc_common_ready) return 1;
    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) return 0;

    /* Wait for RLC PSP autoload complete; abort on timeout or invalid MMIO read. */
    int rlc_ok = 0;
    for (u32 i = 0; i < 20000u; i++) {
        u32 bs = ip_r32(HWID_GC, 1, s_regs.rlc_bootload_status);
        if (bs == 0xFFFFFFFFu) {
            kprintf("amdgpu: RLC_BOOTLOAD_STATUS read 0xFFFFFFFF\n");
            return 0;
        }
        if (bs & RLC_BOOTLOAD_COMPLETE) { rlc_ok = 1; break; }
        udelay(10);
    }
    if (!rlc_ok) {
        kprintf("amdgpu: RLC autoload timeout (status=0x%08x)\n",
                ip_r32(HWID_GC, 1, s_regs.rlc_bootload_status));
        return 0;
    }

    if (s_regs.is_gfx11 && s_regs.use_rs64)
        gfx11_config_rs64();

    u32 cps = 0;
    for (u32 i = 0; i < 10000u; i++) {
        cps = ip_r32(HWID_GC, 0, GC_CP_STAT);
        if (!cps) break;
        udelay(10);
    }
    u32 rlc_pg = ip_r32(HWID_GC, 1, GC_RLC_PG_CNTL);
    kprintf("amdgpu: post-autoload CP_STAT=0x%08x FAULT=0x%08x ME_CNTL=0x%08x RLC_CNTL=0x%08x RLC_STAT=0x%08x PG=0x%08x\n",
            cps, ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS),
            ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl),
            ip_r32(HWID_GC, 1, GC_RLC_CNTL),
            ip_r32(HWID_GC, 1, GC_RLC_STAT), rlc_pg);
    s_cpg_idle = (cps == 0);

    /* Disable GFXOFF handshake on Navi 21 (GC 10.3); set GRBM read timeout to 0xff. */
    if (!s_regs.is_gfx11)
        ip_w32(HWID_GC, 1, GC_RLC_PG_CNTL, rlc_pg | RLC_PG_CNTL_GFXOFF_DISABLE);
    u32 grbm_cntl = ip_r32(HWID_GC, 0, GC_GRBM_CNTL);
    ip_w32(HWID_GC, 0, GC_GRBM_CNTL, (grbm_cntl & ~0xFFu) | 0xFFu);

    /* Program per-ASIC golden registers, GRBM CAM (GC 10.3), SH_MEM apertures,
       and clear GDS/GWS/OA for VMIDs 1..15 BEFORE bringing up MEC0 or GFX0. */
    if (s_regs.is_gfx11) {
        gfx11_init_golden_registers();
    } else {
        gfx0_init_golden_registers();
        gfx0_init_grbm_cam();
    }
    gfx0_init_sh_mem();
    for (u32 vmid = 1u; vmid < 16u; vmid++) {
        ip_w32(HWID_GC, 0, GC_GDS_VMID0_BASE + 2u * vmid, 0u);
        ip_w32(HWID_GC, 0, GC_GDS_VMID0_SIZE + 2u * vmid, 0u);
        ip_w32(HWID_GC, 0, GC_GDS_GWS_VMID0 + vmid, 0u);
        ip_w32(HWID_GC, 0, GC_GDS_OA_VMID0 + vmid, 0u);
    }

    /* Linux gfx_v10_0_rlc_resume / gfx_v11_0_rlc_resume: program RLC_CSIB_* before SRM. */
    stage_zero_vram(STAGE_GFX_CSIB_OFF, 4096);
    s_csb_dw = gfx0_build_csb((volatile u32 *)(s_stage_cpu + STAGE_GFX_CSIB_OFF));
    amdgpu_hdp_flush();
    u64 csib_mc = stage_mc_addr(STAGE_GFX_CSIB_OFF);
    ip_w32(HWID_GC, 1, s_regs.rlc_csib_hi, (u32)(csib_mc >> 32));
    ip_w32(HWID_GC, 1, s_regs.rlc_csib_lo, (u32)(csib_mc & 0xFFFFFFFCull));
    ip_w32(HWID_GC, 1, s_regs.rlc_csib_len, s_csb_dw);

    u32 spm = ip_r32(HWID_GC, 1, s_regs.rlc_spm_mc_cntl);
    ip_w32(HWID_GC, 1, s_regs.rlc_spm_mc_cntl, (spm & ~0xFu) | 0xFu);

    u32 srm = ip_r32(HWID_GC, 1, GC_RLC_SRM_CNTL);
    ip_w32(HWID_GC, 1, GC_RLC_SRM_CNTL, srm | RLC_SRM_CNTL_ENABLE);

    s_gc_common_ready = 1;
    return 1;
}

/* Unmap GFX0 KGQ via KIQ (action: 0 = PREEMPT_QUEUES, 1 = RESET_QUEUES) and wait for fence. */
static int gfx0_kiq_unmap(u32 action)
{
    if (!mec0_ensure_space(20u)) return 0;
    mec0_push(PM4_TYPE3(PM4_OP_UNMAP_QUEUES, 5u));
    mec0_push((action & 3u) | (0u << 4) | (4u << 26) | (1u << 29));
    mec0_push(AMD_DB_GFX0_IDX << 2);
    mec0_push(0u);
    mec0_push(0u);
    mec0_push(0u);
    u64 kf = ++s_mec_fence_seq;
    u64 kfence_mc = (s_gart_ready && s_host_fence_va)
        ? (s_host_fence_gva + PETRAGPU_FENCE_MEC_OFF)
        : stage_mc_addr(STAGE_MEC_WB_OFF + 0xC0);
    mec0_release_mem64(kfence_mc, kf);
    mec0_commit();
    return mec0_wait_fence_ex(kf, 2000, 1, 0);
}

int amdgpu_kexec_quiesce(u32 timeout_ms)
{
    if (!kmutex_lock_timeout(&s_gpu_mtx, timeout_ms)) {
        kprintf("amdgpu: kexec quiesce timed out waiting for s_gpu_mtx (%u ms)\n", timeout_ms);
        return 0;
    }
    s_gpu_quiesced = 1;
    int all_ok = !amdgpu_has_quarantined_vmid();
    if (!all_ok)
        kprintf("amdgpu: kexec quiesce sees quarantined VMID/pin\n");

    u32 halt_mask = s_regs.is_gfx11 ? CP_ME_CNTL_GFX11_HALT : CP_ME_CNTL_ALL_HALT;
    if (s_gfx_ready) {
        grbm_select(0, 0, 0, 0);
        if (ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_ACTIVE) & 1u) {
            if (!gfx0_kiq_unmap(0u) || (ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_ACTIVE) & 1u))
                gfx0_kiq_unmap(1u);
            if (ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_ACTIVE) & 1u) {
                kprintf("amdgpu: kexec quiesce GFX0 HQD still active after unmap\n");
                all_ok = 0;
            }
        }
        u32 me = ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl);
        ip_w32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl, me | halt_mask);
        s_gfx_ready = 0;
    }
    if (s_mec_ready) {
        if (s_mec_failed) {
            all_ok = 0;
        } else if (s_mec_fence_seq && !mec0_wait_fence_ex(s_mec_fence_seq, 500, 1, 0)) {
            kprintf("amdgpu: kexec quiesce MEC0 fence drain timed out\n");
            all_ok = 0;
        }
        grbm_select(1, 0, 0, 0);
        if (ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u) {
            ip_w32(HWID_GC, 0, GC_CP_HQD_DEQUEUE_REQ, 1u);
            for (int t = 0; t < 200; t++) {
                if (!(ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u)) break;
                udelay(50);
            }
            if (ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u) {
                ip_w32(HWID_GC, 0, GC_CP_HQD_DEQUEUE_REQ, 2u);
                for (int t = 0; t < 200; t++) {
                    if (!(ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u)) break;
                    udelay(50);
                }
            }
            if (ip_r32(HWID_GC, 0, GC_CP_HQD_ACTIVE) & 1u) {
                kprintf("amdgpu: kexec quiesce MEC0 HQD still active after dequeue\n");
                all_ok = 0;
            }
        }
        grbm_select(0, 0, 0, 0);
        if (s_regs.use_rs64) {
            u32 rs = ip_r32(HWID_GC, 1, GC11_CP_MEC_RS64_CNTL);
            rs = (rs & ~CP_MEC_RS64_PIPES_ACTIVE) | CP_MEC_RS64_HALT;
            ip_w32(HWID_GC, 1, GC11_CP_MEC_RS64_CNTL, rs);
        } else {
            u32 mc = ip_r32(HWID_GC, s_regs.cp_mec_cntl_base, s_regs.cp_mec_cntl);
            ip_w32(HWID_GC, s_regs.cp_mec_cntl_base, s_regs.cp_mec_cntl, mc | CP_MEC_CNTL_ALL_HALT);
        }
        /* Confirm MEC/CP actually went idle after halting. */
        int mec_idle = 0;
        for (int t = 0; t < 1000; t++) {
            u32 st2 = ip_r32(HWID_GC, 0, GC_GRBM_STATUS2);
            u32 cps = s_regs.is_gfx11 ? 0u : ip_r32(HWID_GC, 0, GC_CP_STAT);
            if (!(st2 & GRBM_STATUS2_CPC_BUSY) && !(cps & 0xFFFFFFFFu)) {
                mec_idle = 1;
                break;
            }
            udelay(50);
        }
        if (!mec_idle) {
            kprintf("amdgpu: kexec quiesce MEC not idle after halt (GRBM_STAT2=0x%08x CP_STAT=0x%08x)\n",
                    ip_r32(HWID_GC, 0, GC_GRBM_STATUS2),
                    s_regs.is_gfx11 ? 0u : ip_r32(HWID_GC, 0, GC_CP_STAT));
            all_ok = 0;
        }
        s_mec_ready = 0;
    }
    if (s_sdma_ready) {
        if (s_sdma_failed) {
            all_ok = 0;
        } else if (s_sdma_fence_seq && !sdma0_wait_host_fence_ex(s_sdma_fence_seq, 500, 1, 0)) {
            kprintf("amdgpu: kexec quiesce SDMA0 fence drain timed out\n");
            all_ok = 0;
        }
        ip_w32(HWID_GC, 0, SDMA0_GFX_DOORBELL,
               ip_r32(HWID_GC, 0, SDMA0_GFX_DOORBELL) & ~SDMA0_DB_ENABLE);
        ip_w32(HWID_GC, 0, SDMA0_GFX_RB_CNTL,
               ip_r32(HWID_GC, 0, SDMA0_GFX_RB_CNTL) & ~SDMA0_RB_ENABLE);
        ip_w32(HWID_GC, 0, SDMA0_GFX_IB_CNTL,
               ip_r32(HWID_GC, 0, SDMA0_GFX_IB_CNTL) & ~SDMA0_IB_ENABLE);
        ip_w32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl,
               ip_r32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl) | SDMA0_F32_HALT);
        int sdma_idle = 0;
        for (int t = 0; t < 1000; t++) {
            if (!(ip_r32(HWID_GC, 0, GC_GRBM_STATUS2) & GRBM_STATUS2_SDMA_BUSY)) {
                sdma_idle = 1;
                break;
            }
            udelay(50);
        }
        if (!sdma_idle) {
            kprintf("amdgpu: kexec quiesce SDMA0 not idle after halt (GRBM_STAT2=0x%08x)\n",
                    ip_r32(HWID_GC, 0, GC_GRBM_STATUS2));
            all_ok = 0;
        }
        s_sdma_ready = 0;
    }

    int safe_disable = all_ok && !amdgpu_has_quarantined_vmid();
    for (u32 v = 1u; v < 8u; v++) {
        if (!s_vmid_pdb2_pa[v]) continue;
        if (safe_disable) {
            if (!amdgpu_vmid_disable(v)) {
                kprintf("amdgpu: kexec quiesce VMID %u disable TLB flush failed\n", v);
                all_ok = 0;
            }
        } else {
            /* Keep translation enabled on an empty zeroed 4 KB PD so any stale
               wave faults cleanly instead of issuing untranslated physical DMA. */
            if (!amdgpu_vmid_set_empty_pd(v))
                kprintf("amdgpu: kexec quiesce VMID %u empty-PD TLB flush failed\n", v);
        }
    }
    int final_ok = all_ok && !amdgpu_has_quarantined_vmid();
    kmutex_unlock(&s_gpu_mtx);
    return final_ok;
}

static u64 s_gfx_retry_after_us = 0;

int amdgpu_gfx0_init(void)
{
    if (s_gpu_quiesced || s_gfx_failed) return 0;
    if (s_gfx_ready) return 1;
    if (s_gfx_retry_after_us && time_us() < s_gfx_retry_after_us) return 0;
    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) return 0;
    if (!amdgpu_gc_common_init()) return 0;
    if (!amdgpu_mec0_init()) return 0;

    u32 halt_mask = s_regs.is_gfx11 ? CP_ME_CNTL_GFX11_HALT : CP_ME_CNTL_ALL_HALT;

    /* Warm reload recovery: if a previous kernel left GFX0 HQD active or unhalted,
       unmap it via KIQ and halt PFP/ME(/CE) BEFORE zeroing ring/WB/MQD in VRAM. */
    grbm_select(0, 0, 0, 0);
    if (ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_ACTIVE) & 1u) {
        kprintf("amdgpu: gfx0_init warm-unmap active GFX0 HQD\n");
        if (!gfx0_kiq_unmap(0u) || (ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_ACTIVE) & 1u)) {
            kprintf("amdgpu: gfx0_init PREEMPT left HQD active; trying RESET_QUEUES\n");
            gfx0_kiq_unmap(1u);
        }
        u32 me = ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl);
        ip_w32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl, me | halt_mask);
        u32 cps = 0;
        for (u32 i = 0; i < 1000u; i++) {
            cps = ip_r32(HWID_GC, 0, GC_CP_STAT);
            if (!cps) break;
            udelay(10);
        }
        s_cpg_idle = (cps == 0);
        kprintf("amdgpu: gfx0_init post-unmap HQD_ACT=%u CP_STAT=0x%08x ME_CNTL=0x%08x\n",
                ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_ACTIVE), cps,
                ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl));
    } else {
        /* Ensure CPG is halted while programming ring/MQD/MAP_QUEUES. */
        u32 me = ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl);
        if ((me & halt_mask) != halt_mask)
            ip_w32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl, me | halt_mask);
    }

    if (!s_cpg_idle) {
        kprintf("amdgpu: CPG not idle after autoload (CP_STAT=0x%08x)\n",
                ip_r32(HWID_GC, 0, GC_CP_STAT));
        gfx0_dump_cpg("CPG_BUSY");
        s_gfx_failed = 1;
        return 0;
    }

    stage_zero_vram(STAGE_GFX_RING_OFF, STAGE_GFX_RING_DW * 4u);
    stage_zero_vram(STAGE_GFX_WB_OFF,   4096);
    stage_zero_vram(STAGE_GFX_MQD_OFF,  4096);
    amdgpu_hdp_flush();

    s_gfx_wptr = 0;
    s_gfx_committed = 0;
    s_gfx_rptr_cached = 0;
    s_gfx_fence_seq = 0;
    if (s_host_fence_va)
        *(volatile u64 *)((volatile u8 *)s_host_fence_va + PETRAGPU_FENCE_GFX_OFF) = 0ull;

    /* Clear pre-existing boot-time faults only before any compute work has run so lazy
       GFX0 init cannot erase a latched fault belonging to an active compute VMID. */
    if (!s_mec_fence_seq) {
        PetraGpuVmFaultAbi pre_flt;
        amdgpu_query_vm_fault(&pre_flt, 1);
    }

    u64 ring_mc = stage_mc_addr(STAGE_GFX_RING_OFF);
    u64 rptr_mc = stage_mc_addr(STAGE_GFX_WB_OFF + 0x00);
    u64 wptr_mc = stage_mc_addr(STAGE_GFX_WB_OFF + 0x40);
    u64 mqd_mc  = stage_mc_addr(STAGE_GFX_MQD_OFF);

    /* Linux 6.12 default path (amdgpu_async_gfx_ring=1): initialize struct v10_gfx_mqd
       (v10_structs.h:156-191, gfx_v10_0_gfx_mqd_init) and map KGQ via KIQ (MEC0). */
    grbm_select(0, 0, 0, 0);

    volatile u32 *mqd = (volatile u32 *)(s_stage_cpu + STAGE_GFX_MQD_OFF);
    mqd[0x80] = (u32)(mqd_mc & ~3ull);                          /* cp_mqd_base_addr */
    mqd[0x81] = (u32)(mqd_mc >> 32);                            /* cp_mqd_base_addr_hi */
    mqd[0x82] = 1u;                                             /* cp_gfx_hqd_active */
    mqd[0x83] = 0u;                                             /* cp_gfx_hqd_vmid */
    mqd[0x86] = ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_PRIORITY) & ~0xFu;
    mqd[0x87] = ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_QUANTUM) | 1u; /* QUANTUM_EN = 1 */
    u64 hqd_base = ring_mc >> 8;
    mqd[0x88] = (u32)hqd_base;                                  /* cp_gfx_hqd_base */
    mqd[0x89] = (u32)(hqd_base >> 32);                          /* cp_gfx_hqd_base_hi */
    mqd[0x8A] = 0u;                                             /* cp_gfx_hqd_rptr */
    mqd[0x8B] = (u32)(rptr_mc & ~3ull);                         /* cp_gfx_hqd_rptr_addr */
    mqd[0x8C] = (u32)(rptr_mc >> 32) & 0xFFFFu;                 /* cp_gfx_hqd_rptr_addr_hi */
    mqd[0x8D] = (u32)(wptr_mc & ~3ull);                         /* cp_rb_wptr_poll_addr_lo */
    mqd[0x8E] = (u32)(wptr_mc >> 32) & 0xFFFFu;                 /* cp_rb_wptr_poll_addr_hi */
    u32 db_ctl = ip_r32(HWID_GC, 0, GC_CP_RB_DOORBELL_CNTL);
    db_ctl = (db_ctl & ~(0x0FFFFFFCu | (1u << 30))) | (AMD_DB_GFX0_IDX << 2) | (1u << 30);
    mqd[0x8F] = db_ctl;                                         /* cp_rb_doorbell_control */
    /* 256 KB ring = 65536 dw -> rb_bufsz = log2(65536)-1 = 15, rb_blksz = 13. */
    u32 hqd_ctl = ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_CNTL);
    hqd_ctl = (hqd_ctl & ~(0x3Fu | (0x3Fu << 8))) | 15u | (13u << 8);
    mqd[0x91] = hqd_ctl;                                        /* cp_gfx_hqd_cntl */
    mqd[0x95] = 0u;                                             /* cp_gfx_hqd_wptr */
    mqd[0x96] = 0u;                                             /* cp_gfx_hqd_wptr_hi */
    u32 mqd_ctl = ip_r32(HWID_GC, 0, GC_CP_GFX_MQD_CONTROL);
    mqd_ctl = (mqd_ctl & ~(0xFu | (1u << 8) | (3u << 24))) | (1u << 8); /* VMID=0, PRIV_STATE=1 */
    mqd[0xA2] = mqd_ctl;                                        /* cp_gfx_mqd_control */

    /* GFX0 Doorbell range (gfx_v10_0_cp_gfx_set_doorbell for async_gfx_ring=1). */
    ip_w32(HWID_GC, 0, GC_CP_RB_DB_RANGE_LO, AMD_DB_GFX0_IDX << 2);
    ip_w32(HWID_GC, 0, GC_CP_RB_DB_RANGE_HI, 0x00000FFCu);
    grbm_select(0, 0, 0, 0);
    amdgpu_hdp_flush();

    /* Map GFX0 KGQ via KIQ (MEC0, ME=1 Pipe=0 Queue=0) with SET_RESOURCES + MAP_QUEUES. */
    if (!mec0_ensure_space(40u)) {
        kprintf("amdgpu: gfx0_init KIQ space failed\n");
        return 0;
    }
    /* PACKET3_SET_RESOURCES (gfx10_kiq_set_resources): vmid_mask=0, queue_type=0 (KIQ). */
    mec0_push(PM4_TYPE3(PM4_OP_SET_RESOURCES, 7u));
    mec0_push(0u);
    mec0_push(0x0000000Eu);                     /* pipe 0 queues 1..3; bit 0 stays KIQ */
    mec0_push(0u);
    mec0_push(0u);
    mec0_push(0u);
    mec0_push(0u);
    mec0_push(0u);

    /* PACKET3_MAP_QUEUES (gfx10_kiq_map_queues): engine_sel=4 (GFX), me=1, pipe=0, q=0, num=1. */
    u32 map_ctl1 = (0u << 4)  | /* QUEUE_SEL = 0 */
                   (0u << 8)  | /* VMID = 0 */
                   (0u << 13) | /* QUEUE = 0 */
                   (0u << 16) | /* PIPE = 0 */
                   (1u << 18) | /* ME = (ring->me == 1 ? 0 : 1) = 1 for GFX me=0 */
                   (0u << 21) | /* QUEUE_TYPE = 0 */
                   (0u << 24) | /* ALLOC_FORMAT = 0 */
                   (4u << 26) | /* ENGINE_SEL = 4 (GFX) */
                   (1u << 29);  /* NUM_QUEUES = 1 */
    mec0_push(PM4_TYPE3(PM4_OP_MAP_QUEUES, 6u));
    mec0_push(map_ctl1);
    mec0_push(AMD_DB_GFX0_IDX << 2);
    mec0_push((u32)mqd_mc);
    mec0_push((u32)(mqd_mc >> 32));
    mec0_push((u32)wptr_mc);
    mec0_push((u32)(wptr_mc >> 32));

    u64 kf = ++s_mec_fence_seq;
    u64 kfence_mc = (s_gart_ready && s_host_fence_va)
        ? (s_host_fence_gva + PETRAGPU_FENCE_MEC_OFF)
        : stage_mc_addr(STAGE_MEC_WB_OFF + 0xC0);
    mec0_release_mem64(kfence_mc, kf);
    mec0_commit();
    /* Do not poison s_mec_failed on timeout: MEC0 may simply be busy with long compute
       work; treat a timeout here as a retryable GFX0 init failure with backoff. */
    if (!mec0_wait_fence_ex(kf, 2000, 1, 0)) {
        kprintf("amdgpu: gfx0_init KIQ MAP_QUEUES timeout (retryable)\n");
        gfx0_dump_cpg("KIQ_MAP_FAIL");
        s_gfx_retry_after_us = time_us() + 2000000ull;
        return 0;
    }

    /* Verify KIQ actually populated GFX0 HQD before unhalting CPG. */
    grbm_select(0, 0, 0, 0);
    u32 hqd_act = ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_ACTIVE);
    u32 hqd_lo  = ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_BASE);
    u32 hqd_hi  = ip_r32(HWID_GC, 0, GC_CP_GFX_HQD_BASE_HI);
    kprintf("amdgpu: KIQ MAP_QUEUES done: HQD_ACT=%u HQD_BASE=0x%08x_%08x (exp 0x%08x_%08x)\n",
            hqd_act, hqd_hi, hqd_lo, (u32)(hqd_base >> 32), (u32)hqd_base);
    if ((hqd_act & 1u) == 0u || hqd_lo != (u32)hqd_base || hqd_hi != (u32)(hqd_base >> 32)) {
        kprintf("amdgpu: gfx0_init KIQ did not map GFX0 HQD\n");
        gfx0_dump_cpg("KIQ_UNMAPPED");
        s_gfx_failed = 1;
        return 0;
    }

    ip_w32(HWID_GC, 0, GC_CP_MAX_CONTEXT, 7u);
    ip_w32(HWID_GC, 0, GC_CP_DEVICE_ID, 1u);

    /* Unhalt PFP, ME (and CE on GFX10) via read-modify-write. */
    gfx0_dump_cpg("PRE_UNHALT");
    u32 me_before = ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl);
    ip_w32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl, me_before & ~halt_mask);
    u32 st = 0;
    for (u32 i = 0; i < 10000u; i++) {
        st = ip_r32(HWID_GC, 0, GC_CP_STAT);
        if (!st) break;
        udelay(10);
    }
    udelay(1000);
    u32 me_now = ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl);
    st = ip_r32(HWID_GC, 0, GC_CP_STAT);
    kprintf("amdgpu: unhalt ME_CNTL 0x%08x->0x%08x CP_STAT=0x%08x\n", me_before, me_now, st);
    gfx0_dump_cpg("POST_UNHALT");
    if ((me_now & halt_mask) || st) {
        gfx0_dump_hang("GFX0_UNHALT");
        s_gfx_failed = 1;
        return 0;
    }

    /* Record clear-state preamble on RB0 (+ SET_BASE CE partition on GFX10 only). */
    volatile u32 *csb = (volatile u32 *)(s_stage_cpu + STAGE_GFX_CSIB_OFF);
    for (u32 i = 0; i < s_csb_dw; i++)
        gfx0_push(csb[i]);
    if (!s_regs.is_gfx11) {
        gfx0_push(PM4_TYPE3(PM4_OP_SET_BASE, 3u));
        gfx0_push(PM4_SET_BASE_CE_PARTITION);
        gfx0_push(0x8000u);
        gfx0_push(0x8000u);
    }
    u64 f0 = ++s_gfx_fence_seq;
    u64 fence_mc = s_host_fence_gva
        ? (s_host_fence_gva + PETRAGPU_FENCE_GFX_OFF)
        : stage_mc_addr(STAGE_GFX_WB_OFF + 0xC0);
    gfx0_release_mem64(fence_mc, f0);
    gfx0_commit();

    if (!gfx0_wait_fence(f0, 2000)) {
        kprintf("amdgpu: gfx0_init cp_gfx_start EOP fence failed (ME_CNTL=0x%08x->0x%08x)\n",
                me_before, ip_r32(HWID_GC, s_regs.cp_me_cntl_base, s_regs.cp_me_cntl));
        return 0;
    }

    s_gfx_ready = 1;
    return 1;
}

int gfx0_submit_ibs(u32 vmid, const PetraGpuCsIbAbi *ibs, u32 count, u64 *fence_out)
{
    if (!s_gfx_ready || s_gfx_failed || !ibs || !count || count > 64u)
        return 0;
    if (s_regs.is_gfx11) {
        for (u32 i = 0; i < count; i++)
            if (ibs[i].flags & PETRAGPU_IB_CE)
                return 0;                       /* GFX11 has no Constant Engine */
    }
    if (vmid >= 1u && vmid < 8u && s_vmid_dirty[vmid]) {
        if (!amdgpu_flush_gcvm_tlb(vmid)) {
            ring_mark_failed(&s_gfx_failed, "GFX0", "GCVM TLB flush timeout");
            return 0;
        }
        s_vmid_dirty[vmid] = 0;
    }
    u32 need_dw = 32u + count * 4u;
    if (!gfx0_ensure_space_ex(need_dw, 0)) return 0;

    gfx0_acquire_mem();
    gfx0_push(PM4_TYPE3(PM4_OP_PFP_SYNC_ME, 1u));
    gfx0_push(0u);
    gfx0_push(PM4_TYPE3(PM4_OP_CONTEXT_CONTROL, 2u));
    gfx0_push(0x80000000u);
    gfx0_push(0x80000000u);

    for (u32 i = 0; i < count; i++) {
        u32 op = (ibs[i].flags & PETRAGPU_IB_CE)
            ? PM4_OP_INDIRECT_BUFFER_CNST
            : PM4_OP_INDIRECT_BUFFER;
        /* Linux gfx_v10_0_ring_emit_ib_gfx: omit INDIRECT_BUFFER_VALID (bit 23) on GFX0. */
        u32 ctrl = (ibs[i].dw_count & 0xFFFFFu) | ((vmid & 0xFu) << 24);
        gfx0_push(PM4_TYPE3(op, 3u));
        gfx0_push((u32)(ibs[i].ib_va & ~3ull));
        gfx0_push((u32)(ibs[i].ib_va >> 32));
        gfx0_push(ctrl);
    }

    u64 seq = ++s_gfx_fence_seq;
    u64 fence_mc = s_host_fence_gva
        ? (s_host_fence_gva + PETRAGPU_FENCE_GFX_OFF)
        : stage_mc_addr(STAGE_GFX_WB_OFF + 0xC0);
    gfx0_release_mem64(fence_mc, seq);
    gfx0_commit();
    if (fence_out) *fence_out = seq;
    return 1;
}

int mec0_submit_vmid0_ib(u64 ib_mc, u32 dw_count, u64 *fence_out)
{
    if (!s_mec_ready || s_mec_failed || !dw_count || dw_count > 0xFFFFFu || (ib_mc & 3ull))
        return 0;
    if (!mec0_ensure_space_ex(24u, 0))
        return 0;

    mec0_push(PM4_TYPE3(PM4_OP_INDIRECT_BUFFER, 3u));
    mec0_push((u32)(ib_mc & ~3ull));
    mec0_push((u32)(ib_mc >> 32));
    mec0_push(PM4_IB_VALID | (dw_count & 0xFFFFFu)); /* explicit VMID = 0 */
    s_mec_static_init = 0;

    u64 fseq = ++s_mec_fence_seq;
    mec0_release_mem64(mec0_fence_mc(), fseq);
    mec0_commit();
    if (fence_out) *fence_out = fseq;
    return 1;
}

int mec0_submit_ibs(u32 vmid, const PetraGpuCsIbAbi *ibs, u32 count, u64 *fence_out)
{
    if (!s_mec_ready || s_mec_failed || !ibs || !count || count > 64u)
        return 0;
    if (vmid >= 1u && vmid < 8u && s_vmid_dirty[vmid]) {
        if (!amdgpu_flush_gcvm_tlb(vmid)) {
            ring_mark_failed(&s_mec_failed, "MEC0", "GCVM TLB flush timeout");
            return 0;
        }
        s_vmid_dirty[vmid] = 0;
    }
    u32 need_dw = 48u + count * 4u;
    if (!mec0_ensure_space_ex(need_dw, 0)) return 0;

    /* Full GL2/GLM/GL1/GLV/GLK/GLI sync matching Linux gfx_v10_0_ring_emit_mem_sync. */
    u32 gcr = GCR_CNTL_GL2_WB | GCR_CNTL_GL2_INV | GCR_CNTL_GLM_WB | GCR_CNTL_GLM_INV |
              GCR_CNTL_GL1_INV | GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV | GCR_CNTL_GLI_INV_ALL;
    mec0_push(PM4_TYPE3(PM4_OP_ACQUIRE_MEM, 7u));
    mec0_push(0u);
    mec0_push(0xFFFFFFFFu);
    mec0_push(0x00FFFFFFu);
    mec0_push(0u);
    mec0_push(0u);
    mec0_push(10u);
    mec0_push(gcr);

    for (u32 i = 0; i < count; i++) {
        u32 ctrl = PM4_IB_VALID | (ibs[i].dw_count & 0xFFFFFu) | ((vmid & 0xFu) << 24);
        mec0_push(PM4_TYPE3(PM4_OP_INDIRECT_BUFFER, 3u));
        mec0_push((u32)(ibs[i].ib_va & ~3ull));
        mec0_push((u32)(ibs[i].ib_va >> 32));
        mec0_push(ctrl);
    }

    /* Drain user compute waves and restore MEC0's active VMID back to 0 via a
       VMID-0 NOP IB so subsequent kernel VMID-0 dispatches never execute under
       the user process's latched VMID. */
    mec0_push(PM4_TYPE3(PM4_OP_EVENT_WRITE, 1u));
    mec0_push(PM4_EVENT_CS_PARTIAL_FLUSH | PM4_EVENT_INDEX_PARTIAL_FLUSH);
    {
        u64 nop_mc = stage_mc_addr(STAGE_MEC_NOP_IB_OFF);
        mec0_push(PM4_TYPE3(PM4_OP_INDIRECT_BUFFER, 3u));
        mec0_push((u32)(nop_mc & ~3ull));
        mec0_push((u32)(nop_mc >> 32));
        mec0_push(PM4_IB_VALID | 8u);               /* VMID = 0 */
    }

    u64 seq = ++s_mec_fence_seq;
    mec0_release_mem64(mec0_fence_mc(), seq);
    mec0_commit();
    s_mec_static_init = 0;
    if (fence_out) *fence_out = seq;
    return 1;
}

#if AMDGPU_DIAG
void amdgpu_cmd_gfxtest(void)
{
    if (gpu_active_ctx_count() > 0) {
        kprintf("  gfxtest: refused while a Ring-3 GPU context is active (owner pid %u %s)\n",
                s_gpu_owner_proc ? s_gpu_owner_proc->pid : 0u,
                s_gpu_owner_proc ? s_gpu_owner_proc->name : "unknown");
        return;
    }
    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) {
        kprintf("  gfxtest: no live AMD GPU BAR5/BAR0/BAR2 available\n");
        return;
    }
    /* Match Linux amdgpu order: setup GCVM/GART BEFORE PSP RLC autoload! */
    kmutex_lock(&s_gpu_mtx);
    int gart_ok = amdgpu_setup_gart();
    kmutex_unlock(&s_gpu_mtx);
    if (!gart_ok) {
        kprintf("  gfxtest: failed to initialize GCVM/GART\n");
        return;
    }
    if (!s_psp_booted && ip_r32(HWID_GC, 0, SDMA0_UCODE_CHECKSUM) == 0) {
        kprintf("  gfxtest: PSP not booted yet -> running pspboot first...\n");
        if (!amdgpu_cmd_pspboot()) {
            kprintf("  gfxtest: aborted (pspboot failed)\n");
            return;
        }
    }
    kmutex_lock(&s_gpu_mtx);
    int gfx_ok = amdgpu_gfx0_init();
    kmutex_unlock(&s_gpu_mtx);
    if (!gfx_ok) {
        kprintf("  gfxtest: failed to initialize GFX0 graphics ring\n");
        return;
    }
    kprintf("  GFX10.3 GFX0 Graphics Ring (PFP/ME/CE) live test (ring MC=0x%llx, DB_IDX=0x%x):\n",
            stage_mc_addr(STAGE_GFX_RING_OFF), AMD_DB_GFX0_IDX);

    volatile u32 *wd_wb = (volatile u32 *)(s_stage_cpu + STAGE_GFX_WB_OFF + 0x80);
    u64 wd_mc = stage_mc_addr(STAGE_GFX_WB_OFF + 0x80);

    /* [1/2] GFX0 PM4 PACKET3_WRITE_DATA (DST_SEL=5 TC_L2, WR_CONFIRM=1) via BAR2 doorbell 0x116. */
    *wd_wb = 0xDEADC0DEu;
    amdgpu_hdp_flush();
    u64 t0 = time_us();
    kmutex_lock(&s_gpu_mtx);
    int sp1 = gfx0_ensure_space(16u);
    if (sp1) {
        gfx0_push(PM4_TYPE3(PM4_OP_WRITE_DATA, 4u));
        gfx0_push(PM4_WRITE_DATA_DST_TC_L2 | PM4_WRITE_DATA_WR_CONFIRM);
        gfx0_push((u32)wd_mc);
        gfx0_push((u32)(wd_mc >> 32));
        gfx0_push(0xCAFEBABEu);
        gfx0_commit();
    }
    kmutex_unlock(&s_gpu_mtx);
    if (!sp1) return;

    if (!sdma0_wait_u32(wd_wb, 0xCAFEBABEu, 500)) {
        kprintf("    [1/2] GFX0 PM4 WRITE_DATA: FAIL (got 0x%08x, exp 0xCAFEBABE)\n", *wd_wb);
        gfx0_dump_hang("GFX_WD");
        return;
    }
    kprintf("    [1/2] GFX0 PM4 WRITE_DATA (PFP/ME/CE doorbell): PASS (%llu us)\n", time_us() - t0);

    /* [2/2] GFX0 CLEAR_STATE + RELEASE_MEM 64-bit host-RAM EOP fence. */
    t0 = time_us();
    u64 f1 = 0;
    kmutex_lock(&s_gpu_mtx);
    int sp2 = gfx0_ensure_space(16u);
    if (sp2) {
        f1 = ++s_gfx_fence_seq;
        gfx0_push(PM4_TYPE3(PM4_OP_CLEAR_STATE, 1u));
        gfx0_push(0u);
        u64 fence_mc = s_host_fence_gva
            ? (s_host_fence_gva + PETRAGPU_FENCE_GFX_OFF)
            : stage_mc_addr(STAGE_GFX_WB_OFF + 0xC0);
        gfx0_release_mem64(fence_mc, f1);
        gfx0_commit();
    }
    kmutex_unlock(&s_gpu_mtx);
    if (!sp2) return;

    if (!gfx0_wait_fence(f1, 500)) {
        kprintf("    [2/2] GFX0 CLEAR_STATE + EOP fence: FAIL\n");
        return;
    }
    kprintf("    [2/2] GFX0 CLEAR_STATE + host-RAM EOP fence: PASS (%llu us)\n", time_us() - t0);
}
#endif

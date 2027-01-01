/* amdgpu_psp.c -- PSP 11.0.7 firmware loading, GCVM page table, SDMA 5.2 copy queue.
 */
#include "amdgpu_int.h"

#define STAGE_PSP_PRI_OFF    0x00000000ull /* 1 MB (1 MB aligned) PSP BL pri   */
#define STAGE_PSP_PRI_SIZE   0x00100000ull /* 1 MB PSP BL staging size         */
#define STAGE_PSP_RING_OFF   0x00100000ull /* 4 KB PSP KM ring (64 * 64 B)     */
#define STAGE_PSP_CMD_OFF    0x00101000ull /* 4 KB PSP cmd/resp buffer         */
#define STAGE_PSP_FENCE_OFF  0x00102000ull /* 4 KB PSP fence buffer            */
#define STAGE_PSP_IPFW_OFF   0x00200000ull /* 2 MB staged IP firmware payloads */
#define STAGE_PSP_IPFW_END   0x00400000ull
#define STAGE_PSP_TMR_OFF    0x00400000ull /* 12 MB (1 MB aligned) PSP TMR     */
#define STAGE_PSP_TMR_MAX    0x00C00000ull
#define STAGE_GART_PT_OFF    0x01000000ull /* 1 MB 1-level GART PT (512 MB)    */
#define STAGE_SDMA_RING_OFF  0x01100000ull /* 16 KB SDMA0 ring (4096 dwords)   */
#define STAGE_SDMA_RING_DW   4096u
#define STAGE_SDMA_RING_MASK (STAGE_SDMA_RING_DW - 1u)
#define STAGE_SDMA_WB_OFF    0x01104000ull /* 4 KB SDMA0 rptr/wptr/test/fence  */
#define STAGE_VM_SCRATCH_OFF 0x01105000ull /* 4 KB system-aperture default page*/

/* PSP 11/13, GCVM, and SDMA 5.2/6.0 register bit fields (gc_10_3_0_sh_mask.h / psp_gfx_if.h) */
#define GFX_CMD_STATUS_MASK            0xFFFFu
#define PSP_TMR_SIZE                   0x400000u
#define PSP_TMR_ALIGNMENT              0x100000u
#define CP_MEC_ISA_CNTL__ISA_MODE_MASK 1u

#define GCVM_INVALIDATE_ENG0_ADDR_RANGE_HI32__LOGI_PAGE_ADDR_RANGE_HI5_MASK 0x0000001Fu
#define GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PTES_MASK                   (1u << 19)
#define GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE0_MASK                   (1u << 20)
#define GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE1_MASK                   (1u << 21)
#define GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE2_MASK                   (1u << 22)
#define GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L1_PTES_MASK                   (1u << 23)

#define GCVM_L2_PROTECTION_FAULT_STATUS__WALKER_ERROR__SHIFT      1
#define GCVM_L2_PROTECTION_FAULT_STATUS__PERMISSION_FAULTS__SHIFT 4
#define GCVM_L2_PROTECTION_FAULT_STATUS__MAPPING_ERROR__SHIFT     8
#define GCVM_L2_PROTECTION_FAULT_STATUS__CID__SHIFT               9
#define GCVM_L2_PROTECTION_FAULT_STATUS__RW__SHIFT                18

#define GCVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32__LOGICAL_PAGE_NUMBER_HI4_MASK           0x0000000Fu
#define GCVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32__LOGICAL_PAGE_NUMBER_HI4_MASK 0x0000000Fu
#define GCMC_VM_AGP_BOT__AGP_BOT_MASK                                                  0x00FFFFFFu

#define GCVM_L2_PROTECTION_FAULT_CNTL2__ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY_MASK (1u << 18)
#define GCVM_L2_PROTECTION_FAULT_CNTL__CRASH_ON_NO_RETRY_FAULT_MASK               (1u << 30)
#define GCVM_L2_PROTECTION_FAULT_CNTL__CRASH_ON_RETRY_FAULT_MASK                  (1u << 31)

#define GCVM_L2_CNTL__ENABLE_L2_CACHE_MASK                          (1u << 0)
#define GCVM_L2_CNTL__ENABLE_L2_FRAGMENT_PROCESSING_MASK            (1u << 1)
#define GCVM_L2_CNTL__ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY_MASK (1u << 11)
#define GCVM_L2_CNTL__PDE_FAULT_CLASSIFICATION_MASK                 (1u << 18)
#define GCVM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE__SHIFT          19u
#define GCVM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE_MASK            (3u << 19)
#define GCVM_L2_CNTL__IDENTITY_MODE_FRAGMENT_SIZE_MASK              (0x1Fu << 21)

#define GCVM_L2_CNTL2__INVALIDATE_ALL_L1_TLBS_MASK (1u << 0)
#define GCVM_L2_CNTL2__INVALIDATE_L2_CACHE_MASK    (1u << 1)

#define mmGCVM_L2_CNTL3_DEFAULT                           0x80100007u
#define GCVM_L2_CNTL3__BANK_SELECT_MASK                   0x3Fu
#define GCVM_L2_CNTL3__L2_CACHE_BIGK_FRAGMENT_SIZE__SHIFT 15u
#define GCVM_L2_CNTL3__L2_CACHE_BIGK_FRAGMENT_SIZE_MASK   (0x1Fu << 15)

#define mmGCVM_L2_CNTL4_DEFAULT                          0x000000c1u
#define GCVM_L2_CNTL4__VMC_TAP_PDE_REQUEST_PHYSICAL_MASK (1u << 6)
#define GCVM_L2_CNTL4__VMC_TAP_PTE_REQUEST_PHYSICAL_MASK (1u << 7)

#define mmGCVM_L2_CNTL5_DEFAULT                           0x00003fe0u
#define GCVM_L2_CNTL5__L2_CACHE_SMALLK_FRAGMENT_SIZE_MASK 0x1Fu

#define GCVM_CONTEXT0_CNTL__ENABLE_CONTEXT_MASK                         1u
#define GCVM_CONTEXT0_CNTL__PAGE_TABLE_DEPTH_MASK                       (3u << 1)
#define GCVM_CONTEXT0_CNTL__RETRY_PERMISSION_OR_INVALID_PAGE_FAULT_MASK (1u << 7)

#define SDMA_PKT_GCR_REQ_PAYLOAD2_gcr_control_15_0_mask   0xFFFFu
#define SDMA_PKT_GCR_REQ_PAYLOAD3_gcr_control_18_16_mask  7u
#define SDMA0_CNTL__UTC_L1_ENABLE_MASK                    (1u << 1)
#define SDMA0_CNTL__MIDCMD_PREEMPT_ENABLE_MASK            (1u << 5)
#define SDMA0_CNTL__AUTO_CTXSW_ENABLE_MASK                (1u << 18)
#define SDMA0_GFX_RB_CNTL__RB_SIZE__SHIFT                 1u
#define SDMA0_GFX_RB_CNTL__RB_SIZE_MASK                   0x3Eu
#define SDMA0_GFX_RB_CNTL__RPTR_WRITEBACK_ENABLE_MASK     (1u << 12)
#define SDMA0_GFX_RB_WPTR_POLL_CNTL__F32_POLL_ENABLE_MASK (1u << 2)
#define BIF_SDMA0_DOORBELL_RANGE__SIZE__SHIFT             16u
#define SDMA0_UTCL1_PAGE__LLC_NOALLOC_MASK                (1u << 24)

static void *s_dummy_fault_va;
static u64 s_dummy_fault_pa;
static void *s_empty_pd_va;
static u64 s_empty_pd_pa;
static AmdVmFault s_vmid_fault[8];
static u32 s_last_fault_vmid;
static u64 s_psp_tmr_vram_off;
static u64 s_psp_tmr_size;
static int s_psp_dmub_loaded;
u64 s_rs64_pfp_start;
u64 s_rs64_me_start;
u64 s_rs64_mec_start;

static void psp_mark_failed(const char *why)
{
    if (!s_psp_failed) {
        kprintf("amdgpu: PSP marked failed (%s); refusing further PSP commands until reboot\n",
                why);
    }

    s_psp_failed = 1;
    s_psp_ring_ready = 0;
}

static int fw_sos_sub_ok(u64 arr_off, u64 rel_off, u64 size, u64 ucode_sz, u64 file_sz)
{
    if (rel_off > ucode_sz || size > ucode_sz - rel_off) {
        return 0;
    }

    if (arr_off > file_sz || rel_off > file_sz - arr_off || size > file_sz - arr_off - rel_off) {
        return 0;
    }

    return 1;
}

static int fw_file_sub_ok(u64 min_off, u64 off, u64 size, u64 file_sz)
{
    if (off < min_off || off > file_sz || size > file_sz - off) {
        return 0;
    }

    return 1;
}

/* ------------------------------------------- PSP 11.0.7, GCVM GART & SDMA 5.2 */

static AmdFwImage *find_loaded_fw(const char *name)
{
    for (u32 i = 0; i < ARRAY_LEN(s_fw_imgs); i++) {
        if (s_fw_imgs[i].loaded && s_fw_imgs[i].name && kstrcmp(s_fw_imgs[i].name, name) == 0) {
            return &s_fw_imgs[i];
        }
    }
    return NULL;
}

void amdgpu_sleep_ms(u32 ms, void *chan)
{
    if (!ms) {
        return;
    }

    if (sched_is_idle()) {
        udelay(ms * 1000u);
        return;
    }

    u64 t0 = time_us();
    u64 target_us = (u64)ms * 1000ull;
    while (time_us() - t0 < target_us) {
        u64 elapsed = time_us() - t0;
        if (target_us - elapsed < 1000ull) {
            udelay((u32)(target_us - elapsed));
            break;
        }

        sched_sleep(chan, 1);
    }
}

static int psp_wait_reg(u32 mp0_off, u32 mask, u32 expect, u32 timeout_ms)
{
    u64 t0 = time_us();
    u64 limit_us = (u64)timeout_ms * 1000ull;
    for (;;) {
        if ((ip_r32(HWID_MP0, s_regs.mp0_base_idx, mp0_off) & mask) == expect) {
            return 1;
        }

        if (time_us() - t0 >= limit_us) {
            return 0;
        }

        amdgpu_poll_pause(t0, 100u, &s_psp_fence);
    }
}

static int psp_bl_load_blob(const char *tag, const u8 *data, u32 size, u32 bl_cmd, int is_sos)
{
    if (s_psp_failed) {
        return 0;
    }

    if (!data || !size) {
        return 0;
    }

    if ((u64)size > STAGE_PSP_PRI_SIZE) {
        kprintf("    PSP BL %s: blob size %u exceeds %llu B staging limit\n", tag, size,
                STAGE_PSP_PRI_SIZE);
        return 0;
    }

    u32 sol = ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_81);
    if (sol != 0u && sol != 0xFFFFFFFFu) {
        return 1; /* SOS already alive */
    }

    if (!psp_wait_reg(MP0_C2PMSG_35, PSP_C2PMSG_READY, PSP_C2PMSG_READY, 1000)) {
        kprintf("    PSP BL %s: C2P35 not ready (0x%08x)\n", tag,
                ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_35));
        psp_mark_failed("bootloader C2P35 not ready");
        return 0;
    }

    stage_memcpy_to_vram(STAGE_PSP_PRI_OFF, data, size);
    amdgpu_hdp_flush();
    u64 pri_mc = stage_mc_addr(STAGE_PSP_PRI_OFF);
    ip_w32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_36, (u32)(pri_mc >> 20));
    ip_w32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_35, bl_cmd);

    if (is_sos) {
        amdgpu_sleep_ms(20u, &s_psp_fence);
        u64 t0 = time_us();
        for (;;) {
            sol = ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_81);
            if (sol != 0u && sol != 0xFFFFFFFFu) {
                return 1;
            }

            if (time_us() - t0 >= 2000000ull) {
                break;
            }

            amdgpu_poll_pause(t0, 100u, &s_psp_fence);
        }
        kprintf("    PSP BL sos: timeout waiting for C2P81 (C2P35=0x%08x C2P81=0x%08x)\n",
                ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_35),
                ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_81));
        psp_mark_failed("bootloader SOS timeout");
        return 0;
    }

    if (!psp_wait_reg(MP0_C2PMSG_35, PSP_C2PMSG_READY, PSP_C2PMSG_READY, 1500)) {
        kprintf("    PSP BL %s: timeout (C2P35=0x%08x)\n", tag,
                ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_35));
        psp_mark_failed("bootloader blob timeout");
        return 0;
    }

    return 1;
}

static int psp_ring_create_km(void)
{
    if (s_psp_failed) {
        return 0;
    }

    if (s_psp_ring_ready) {
        return 1;
    }

    if (!psp_wait_reg(MP0_C2PMSG_64, PSP_C2PMSG_READY, PSP_C2PMSG_READY, 1000)) {
        kprintf("    PSP KM ring: SOS not ready (C2P64=0x%08x)\n",
                ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_64));
        psp_mark_failed("SOS not ready for KM ring");
        return 0;
    }

    stage_zero_vram(STAGE_PSP_RING_OFF, 4096);
    stage_zero_vram(STAGE_PSP_CMD_OFF, 4096);
    stage_zero_vram(STAGE_PSP_FENCE_OFF, 4096);
    amdgpu_hdp_flush();

    u64 rmc = stage_mc_addr(STAGE_PSP_RING_OFF);
    for (int attempt = 0; attempt < 2; attempt++) {
        ip_w32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_69, (u32)rmc);
        ip_w32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_70, (u32)(rmc >> 32));
        ip_w32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_71, 4096u);
        ip_w32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_64, PSP_RING_TYPE_KM << 16);
        amdgpu_sleep_ms(20u, &s_psp_fence);

        if (psp_wait_reg(MP0_C2PMSG_64, PSP_C2PMSG_READY | GFX_CMD_STATUS_MASK, PSP_C2PMSG_READY,
                         1500)) {
            s_psp_ring_ready = 1;
            s_psp_fence = 0;
            return 1;
        }

        u32 st = ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_64);

        /* If a prior kernel/run left a KM ring open, destroy it and retry once. */
        if (attempt == 0 && (st & PSP_C2PMSG_READY) && (st & GFX_CMD_STATUS_MASK) != 0u) {
            kprintf("    PSP KM ring create returned C2P64=0x%08x; destroying stale ring and "
                    "retrying...\n",
                    st);
            ip_w32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_64, PSP_CTRL_DESTROY_RINGS);
            amdgpu_sleep_ms(20u, &s_psp_fence);

            if (!psp_wait_reg(MP0_C2PMSG_64, PSP_C2PMSG_READY, PSP_C2PMSG_READY, 1500)) {
                break;
            }

            continue;
        }

        break;
    }
    kprintf("    PSP KM ring create failed (C2P64=0x%08x)\n",
            ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_64));
    psp_mark_failed("KM ring create failed");
    return 0;
}

static int psp_submit_cmd_ex(const char *tag, AmdPspCmdResp *cmd, int fail_on_status)
{
    if (s_psp_failed || !s_psp_ring_ready) {
        return 0;
    }

    stage_zero_vram(STAGE_PSP_CMD_OFF, 4096);
    stage_memcpy_to_vram(STAGE_PSP_CMD_OFF, cmd, sizeof *cmd);

    u32 wptr = ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_67);
    const u32 ring_dw = 4096u / 4u;

    const u32 frame_dw = sizeof(AmdPspRbFrame) / 4u;
    if ((wptr % frame_dw) != 0 || wptr >= ring_dw) {
        wptr = 0;
    }

    u32 fval = ++s_psp_fence;
    u64 cmd_mc = stage_mc_addr(STAGE_PSP_CMD_OFF);
    u64 fnc_mc = stage_mc_addr(STAGE_PSP_FENCE_OFF);
    AmdPspRbFrame fr;
    memset(&fr, 0, sizeof fr);
    fr.cmd_buf_addr_lo = (u32)cmd_mc;
    fr.cmd_buf_addr_hi = (u32)(cmd_mc >> 32);
    fr.fence_addr_lo = (u32)fnc_mc;
    fr.fence_addr_hi = (u32)(fnc_mc >> 32);
    fr.fence_value = fval;

    stage_memcpy_to_vram(STAGE_PSP_RING_OFF + (u64)wptr * 4ull, &fr, sizeof fr);
    amdgpu_hdp_flush();
    ip_w32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_67, (wptr + frame_dw) % ring_dw);

    volatile u32 *fcpu = (volatile u32 *)(s_stage_cpu + STAGE_PSP_FENCE_OFF);
    int ok = 0;
    u64 t0 = time_us();
    for (;;) {
        amdgpu_hdp_invalidate();

        if (*fcpu == fval) {
            ok = 1;
            break;
        }

        if (time_us() - t0 >= 2000000ull) {
            break;
        }

        amdgpu_poll_pause(t0, 100u, &s_psp_fence);
    }
    /* Copy response back (read via volatile 32-bit loads after HDP invalidate). */
    amdgpu_hdp_invalidate();
    volatile u32 *rcpu = (volatile u32 *)(s_stage_cpu + STAGE_PSP_CMD_OFF + 864);
    u32 *rdst = (u32 *)&cmd->resp;
    for (u32 i = 0; i < sizeof(AmdPspResp) / 4; i++) {
        rdst[i] = rcpu[i];
    }

    if (!ok) {
        kprintf("    PSP cmd %s TIMEOUT (fence=%u exp=%u wptr=%u rptr=%u C2P64=0x%08x)\n", tag,
                *fcpu, fval, ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_67),
                ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_68),
                ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_64));
        psp_mark_failed("command timeout");
        return 0;
    }

    if (cmd->resp.status != 0) {
        kprintf("    PSP cmd %s: status=0x%08x (non-zero)\n", tag, cmd->resp.status);

        if (fail_on_status) {
            psp_mark_failed("command returned non-zero status");
        }

        return 0;
    }

    return 1;
}

static int psp_submit_cmd(const char *tag, AmdPspCmdResp *cmd)
{
    return psp_submit_cmd_ex(tag, cmd, 1);
}

static int psp_stage_and_load_ip_ex(const char *tag, u32 fw_type, const void *src, u32 size,
                                    u64 *ipfw_cur, int fail_on_status)
{
    if (!src || !size) {
        return 1;
    }

    u64 off = (*ipfw_cur + 4095ull) & ~4095ull;
    if (off + size > STAGE_PSP_IPFW_END) {
        kprintf("    PSP IP %s: staging overflow\n", tag);
        return 0;
    }

    stage_memcpy_to_vram(off, src, size);
    amdgpu_hdp_flush();
    *ipfw_cur = off + size;

    u64 mc = stage_mc_addr(off);
    memset(&s_psp_cmd_tmp, 0, sizeof s_psp_cmd_tmp);
    s_psp_cmd_tmp.cmd_id = PSP_CMD_LOAD_IP_FW;
    s_psp_cmd_tmp.cmd.load_ip_fw.fw_phy_addr_lo = (u32)mc;
    s_psp_cmd_tmp.cmd.load_ip_fw.fw_phy_addr_hi = (u32)(mc >> 32);
    s_psp_cmd_tmp.cmd.load_ip_fw.fw_size = size;
    s_psp_cmd_tmp.cmd.load_ip_fw.fw_type = fw_type;

    if (!psp_submit_cmd_ex(tag, &s_psp_cmd_tmp, fail_on_status)) {
        return 0;
    }

    kprintf("    PSP load %-12s type=%2u  %6u B  status=0x%x\n", tag, fw_type, size,
            s_psp_cmd_tmp.resp.status);
    return s_psp_cmd_tmp.resp.status == 0u;
}

static int psp_stage_and_load_ip(const char *tag, u32 fw_type, const void *src, u32 size,
                                 u64 *ipfw_cur)
{
    return psp_stage_and_load_ip_ex(tag, fw_type, src, size, ipfw_cur, 1);
}

/* Stage one firmware blob at STAGE_PSP_IPFW_OFF and submit LOAD_IP_FW.
 * Because psp_submit_cmd() is synchronous and PSP copies each blob into TMR
 * before signaling its fence, Phoenix reuses STAGE_PSP_IPFW_OFF per blob so
 * RS64 code + multi-pipe stacks never overflow the 2 MB staging window. */
static int psp_load_ip_bounce(const char *tag, u32 fw_type, const void *src, u32 size)
{
    u64 cur = STAGE_PSP_IPFW_OFF;
    return psp_stage_and_load_ip_ex(tag, fw_type, src, size, &cur, 1);
}

static int psp_load_ip_bounce_optional(const char *tag, u32 fw_type, const void *src, u32 size)
{
    u64 cur = STAGE_PSP_IPFW_OFF;
    return psp_stage_and_load_ip_ex(tag, fw_type, src, size, &cur, 0);
}

static int psp_load_rs64_gfx(const char *tag, const AmdFwImage *img, u32 ucode_type,
                             const u32 *stack_types, u32 nstacks, u64 *start_addr_out)
{
    if (!img || img->file_size < sizeof(AmdGfxFwHdrV2)) {
        kprintf("  pspboot: %s RS64 image missing or too short\n", tag);
        return 0;
    }

    const u8 *raw = (const u8 *)img->va;
    AmdGfxFwHdrV2 h;
    memcpy(&h, raw, sizeof h);

    if (h.hdr.header_version_major != 2u || h.hdr.header_size_bytes < sizeof(AmdGfxFwHdrV2)) {
        kprintf("  pspboot: %s unexpected header v%u.%u (expected v2.0 RS64)\n", tag,
                h.hdr.header_version_major, h.hdr.header_version_minor);
        return 0;
    }

    if (!h.ucode_size_bytes ||
        !fw_file_sub_ok(h.hdr.header_size_bytes, h.hdr.ucode_array_offset_bytes, h.ucode_size_bytes,
                        img->file_size) ||
        (h.data_size_bytes && !fw_file_sub_ok(h.hdr.header_size_bytes, h.data_offset_bytes,
                                              h.data_size_bytes, img->file_size))) {
        kprintf("  pspboot: %s RS64 sub-image out of bounds (file=%llu)\n", tag, img->file_size);
        return 0;
    }

    if (!psp_load_ip_bounce(tag, ucode_type, raw + h.hdr.ucode_array_offset_bytes,
                            h.ucode_size_bytes)) {
        return 0;
    }

    if (h.data_size_bytes) {
        for (u32 i = 0; i < nstacks; i++) {
            if (!psp_load_ip_bounce(tag, stack_types[i], raw + h.data_offset_bytes,
                                    h.data_size_bytes)) {
                return 0;
            }
        }
    }

    if (start_addr_out) {
        *start_addr_out = ((u64)h.ucode_start_addr_hi << 32) | (u64)h.ucode_start_addr_lo;
    }

    return 1;
}

/* Validate a loaded DCN 3.1.4 DMCUB firmware image header and return its payload slice. */
static int psp_validate_dmub_image(const AmdFwImage *dmcub_image, u32 *offset_out, u32 *size_out)
{
    if (!dmcub_image || dmcub_image->file_size < sizeof(AmdDmcubFwHdrV1)) {
        return 0;
    }

    AmdDmcubFwHdrV1 dmcub_header;
    memcpy(&dmcub_header, dmcub_image->va, sizeof dmcub_header);
    u32 dmcub_offset = dmcub_header.header.ucode_array_offset_bytes;
    u32 dmcub_size = dmcub_header.inst_const_bytes;

    if (dmcub_header.header.header_version_major != 1u ||
        dmcub_header.header.header_size_bytes < sizeof(AmdDmcubFwHdrV1) || dmcub_size == 0u ||
        !fw_file_sub_ok(dmcub_header.header.header_size_bytes, dmcub_offset, dmcub_size,
                        dmcub_image->file_size)) {
        return 0;
    }

    *offset_out = dmcub_offset;
    *size_out = dmcub_size;
    return 1;
}

/* Upload a validated DCN 3.1.4 DMCUB firmware image through PSP without marking PSP failed on
 * a rejected optional image status. Returns 1 on success, 0 on PSP load failure, -1 if invalid. */
static int psp_load_dmub_image(const AmdFwImage *dmcub_image, u32 *size_out)
{
    u32 dmcub_offset = 0u;
    u32 dmcub_size = 0u;

    if (!psp_validate_dmub_image(dmcub_image, &dmcub_offset, &dmcub_size)) {
        return -1;
    }

    if (size_out) {
        *size_out = dmcub_size;
    }

    const u8 *dmcub_bytes = (const u8 *)dmcub_image->va;

    if (!psp_load_ip_bounce_optional("DMUB", PSP_FW_DMUB, dmcub_bytes + dmcub_offset, dmcub_size)) {
        return 0;
    }

    s_psp_dmub_loaded = 1;
    return 1;
}

/* PSP 13.0.4 / 13.0.11 bring-up for AMD Radeon 780M / Phoenix / Hawk Point APUs.
 * Caller holds s_gpu_mtx. On Phoenix APUs, PSP SOS and SMU are already booted by
 * UEFI/AGESA, so we verify SOS sign-of-life, create the KM ring, load TOC, setup
 * TMR, load IMU + SDMA6 + RS64 PFP/ME/MEC + RLC, and trigger RLC autoload. */
static int amdgpu_pspboot_phoenix_locked(void)
{
    int is_phx2 = (s_hw_info.gc_rev == 4u);
    const char *toc_name = is_phx2 ? "psp_13_0_11_toc.bin" : "psp_13_0_4_toc.bin";
    const char *imu_name = is_phx2 ? "gc_11_0_4_imu.bin" : "gc_11_0_1_imu.bin";
    const char *rlc_name = is_phx2 ? "gc_11_0_4_rlc.bin" : "gc_11_0_1_rlc.bin";
    const char *pfp_name = is_phx2 ? "gc_11_0_4_pfp.bin" : "gc_11_0_1_pfp.bin";
    const char *me_name = is_phx2 ? "gc_11_0_4_me.bin" : "gc_11_0_1_me.bin";
    const char *mec_name = is_phx2 ? "gc_11_0_4_mec.bin" : "gc_11_0_1_mec.bin";

    if (!find_loaded_fw(toc_name)) {
        amdgpu_fwload_locked();
    }

    AmdFwImage *toc_img = find_loaded_fw(toc_name);
    AmdFwImage *imu_img = find_loaded_fw(imu_name);
    AmdFwImage *sdma_img = find_loaded_fw("sdma_6_0_1.bin");
    AmdFwImage *rlc_img = find_loaded_fw(rlc_name);
    AmdFwImage *pfp_img = find_loaded_fw(pfp_name);
    AmdFwImage *me_img = find_loaded_fw(me_name);

    AmdFwImage *mec_img = find_loaded_fw(mec_name);
    if (!toc_img || !sdma_img || !rlc_img || !pfp_img || !me_img || !mec_img) {
        kprintf("  pspboot(phoenix): missing required firmware blobs (%s, sdma_6_0_1.bin, %s, %s, "
                "%s, %s)\n",
                toc_name, rlc_name, pfp_name, me_name, mec_name);
        return 0;
    }

    u32 sol = ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_81);
    kprintf("  PSP 13.0.%u bring-up (Phoenix GC 11.0.%u, FB=0x%llx..0x%llx, C2P81=0x%08x):\n",
            is_phx2 ? 11u : 4u, s_hw_info.gc_rev, s_fb_start, s_fb_end, sol);

    if (sol == 0u || sol == 0xFFFFFFFFu) {
        kprintf("  pspboot(phoenix): BIOS PSP SOS not alive (C2P81=0x%08x)\n", sol);
        return 0;
    }

    /* 1. Create PSP KM command ring. */
    if (!psp_ring_create_km()) {
        return 0;
    }

    /* 2. Load standalone TOC blob to query required TMR size. */
    u32 tmr_sz = PSP_TMR_SIZE;
    {
        u32 toc_off = toc_img->hdr.ucode_array_offset_bytes;

        u32 toc_sz = toc_img->hdr.ucode_size_bytes;
        if (!toc_sz || (u64)toc_sz > STAGE_PSP_PRI_SIZE ||
            !fw_file_sub_ok(toc_img->hdr.header_size_bytes, toc_off, toc_sz, toc_img->file_size)) {
            kprintf("    PSP LOAD_TOC: invalid TOC offset/size (off=%u sz=%u file=%llu)\n", toc_off,
                    toc_sz, toc_img->file_size);
            return 0;
        }

        const u8 *toc_p = (const u8 *)toc_img->va + toc_off;
        stage_memcpy_to_vram(STAGE_PSP_PRI_OFF, toc_p, toc_sz);
        amdgpu_hdp_flush();
        u64 toc_mc = stage_mc_addr(STAGE_PSP_PRI_OFF);
        memset(&s_psp_cmd_tmp, 0, sizeof s_psp_cmd_tmp);
        s_psp_cmd_tmp.cmd_id = PSP_CMD_LOAD_TOC;
        s_psp_cmd_tmp.cmd.load_toc.toc_phy_addr_lo = (u32)toc_mc;
        s_psp_cmd_tmp.cmd.load_toc.toc_phy_addr_hi = (u32)(toc_mc >> 32);
        s_psp_cmd_tmp.cmd.load_toc.toc_size = toc_sz;

        if (!psp_submit_cmd("LOAD_TOC", &s_psp_cmd_tmp)) {
            return 0;
        }

        if (s_psp_cmd_tmp.resp.tmr_size) {
            tmr_sz = s_psp_cmd_tmp.resp.tmr_size;
        }

        kprintf("    PSP LOAD_TOC: status=0x%x  tmr_size=%u KB\n", s_psp_cmd_tmp.resp.status,
                tmr_sz >> 10);
    }
    tmr_sz = (tmr_sz + (PSP_TMR_ALIGNMENT - 1u)) & ~(PSP_TMR_ALIGNMENT - 1u);
    u64 tmr_vram_off = 0;

    if (!tmr_sz || tmr_sz > (64u << 20)) {
        kprintf("  pspboot(phoenix): invalid requested TMR size %u KB (max 64 MB)\n", tmr_sz >> 10);
        return 0;
    }

    if (tmr_sz <= STAGE_PSP_TMR_MAX) {
        tmr_vram_off = VRAM_STAGE_OFF + STAGE_PSP_TMR_OFF;
    } else {
        /* Phoenix TOC requests a 64 MB TMR; place it at top of high VRAM below
         * LIVE_VRAM_TOP_RSV (CPU never accesses TMR; excluded from s_live_vram_hi). */
        if (s_vram_total_bytes <= LIVE_VRAM_TOP_RSV + tmr_sz) {
            kprintf("  pspboot(phoenix): VRAM (%llu MB) too small for %u MB TMR\n",
                    s_vram_total_bytes >> 20, tmr_sz >> 20);
            return 0;
        }

        tmr_vram_off = (s_vram_total_bytes - LIVE_VRAM_TOP_RSV - (u64)tmr_sz) &
                       ~((u64)PSP_TMR_ALIGNMENT - 1ull);
        if (tmr_vram_off < LIVE_VRAM_MIN_OFF + (64ull << 20)) {
            kprintf(
                "  pspboot(phoenix): high-VRAM TMR offset 0x%llx overlaps staging/visible VRAM\n",
                tmr_vram_off);
            return 0;
        }
    }

    s_psp_tmr_vram_off = tmr_vram_off;
    s_psp_tmr_size = tmr_sz;

    /* 3. Setup PSP Trusted Memory Region (TMR). */
    {
        u64 tmr_mc = s_fb_start + tmr_vram_off;
        u64 tmr_pa = s_vram_base_off + tmr_vram_off;
        memset(&s_psp_cmd_tmp, 0, sizeof s_psp_cmd_tmp);
        s_psp_cmd_tmp.cmd_id = PSP_CMD_SETUP_TMR;
        s_psp_cmd_tmp.cmd.setup_tmr.buf_phy_addr_lo = (u32)tmr_mc;
        s_psp_cmd_tmp.cmd.setup_tmr.buf_phy_addr_hi = (u32)(tmr_mc >> 32);
        s_psp_cmd_tmp.cmd.setup_tmr.buf_size = tmr_sz;
        s_psp_cmd_tmp.cmd.setup_tmr.tmr_flags = 2u;
        s_psp_cmd_tmp.cmd.setup_tmr.system_phy_addr_lo = (u32)tmr_pa;
        s_psp_cmd_tmp.cmd.setup_tmr.system_phy_addr_hi = (u32)(tmr_pa >> 32);

        if (!psp_submit_cmd("SETUP_TMR", &s_psp_cmd_tmp)) {
            return 0;
        }

        kprintf("    PSP SETUP_TMR: MC=0x%llx PA=0x%llx off=0x%llx sz=%u KB status=0x%x\n", tmr_mc,
                tmr_pa, tmr_vram_off, tmr_sz >> 10, s_psp_cmd_tmp.resp.status);
    }

    /* 4. Load IMU (IRAM + DRAM) if present (Linux amdgpu_ucode_init_single_fw:
     *    IMU_I sits at ucode_array_offset_bytes; IMU_D immediately follows IMU_I). */
    if (imu_img) {
        if (imu_img->file_size < sizeof(AmdImuFwHdrV1)) {
            kprintf("  pspboot(phoenix): IMU image too short (%llu B)\n", imu_img->file_size);
            return 0;
        }

        const u8 *ib = (const u8 *)imu_img->va;
        AmdImuFwHdrV1 ih;
        memcpy(&ih, ib, sizeof ih);

        if (ih.hdr.header_version_major != 1u || ih.hdr.header_size_bytes < sizeof(AmdImuFwHdrV1)) {
            kprintf("  pspboot(phoenix): unsupported IMU header v%u.%u (hdr_sz=%u)\n",
                    ih.hdr.header_version_major, ih.hdr.header_version_minor,
                    ih.hdr.header_size_bytes);
            return 0;
        }

        u64 iram_off = ih.hdr.ucode_array_offset_bytes;
        u64 iram_sz = ih.imu_iram_ucode_size_bytes;
        u64 dram_off = iram_off + iram_sz;
        u64 dram_sz = ih.imu_dram_ucode_size_bytes;

        if (iram_sz) {
            if (!fw_file_sub_ok(ih.hdr.header_size_bytes, iram_off, iram_sz, imu_img->file_size)) {
                kprintf("  pspboot(phoenix): IMU_I out of bounds (off=%llu sz=%llu file=%llu)\n",
                        iram_off, iram_sz, imu_img->file_size);
                return 0;
            }

            if (!psp_load_ip_bounce("IMU_I", PSP_FW_IMU_I, ib + iram_off, (u32)iram_sz)) {
                return 0;
            }
        }

        if (dram_sz) {
            if (!fw_file_sub_ok(ih.hdr.header_size_bytes, dram_off, dram_sz, imu_img->file_size)) {
                kprintf("  pspboot(phoenix): IMU_D out of bounds (off=%llu sz=%llu file=%llu)\n",
                        dram_off, dram_sz, imu_img->file_size);
                return 0;
            }

            if (!psp_load_ip_bounce("IMU_D", PSP_FW_IMU_D, ib + dram_off, (u32)dram_sz)) {
                return 0;
            }
        }
    }

    /* 5. Load SDMA 6.0.1 (requires v2.0 ctx TH0 + ctl TH1 header). */
    {
        if (sdma_img->hdr.header_version_major < 2u ||
            sdma_img->file_size < sizeof(AmdSdmaFwHdrV2)) {
            kprintf("  pspboot(phoenix): SDMA 6.0 requires v2.0 header (got v%u.%u, %llu B)\n",
                    sdma_img->hdr.header_version_major, sdma_img->hdr.header_version_minor,
                    sdma_img->file_size);
            return 0;
        }

        const u8 *sb = (const u8 *)sdma_img->va;
        AmdSdmaFwHdrV2 sh;
        memcpy(&sh, sb, sizeof sh);
        u32 th0_off = sh.hdr.ucode_array_offset_bytes;
        u32 th0_sz = sh.ctx_ucode_size_bytes;
        u32 th1_off = sh.ctl_ucode_offset;

        u32 th1_sz = sh.ctl_ucode_size_bytes;
        if (!th0_sz || sh.hdr.header_size_bytes < sizeof(AmdSdmaFwHdrV2) ||
            !fw_file_sub_ok(sh.hdr.header_size_bytes, th0_off, th0_sz, sdma_img->file_size) ||
            (th1_sz &&
             !fw_file_sub_ok(sh.hdr.header_size_bytes, th1_off, th1_sz, sdma_img->file_size))) {
            kprintf("  pspboot(phoenix): SDMA v2 sub-image out of bounds\n");
            return 0;
        }

        if (!psp_load_ip_bounce("SDMA_TH0", PSP_FW_SDMA_UCODE_TH0, sb + th0_off, th0_sz)) {
            return 0;
        }

        if (th1_sz &&
            !psp_load_ip_bounce("SDMA_TH1", PSP_FW_SDMA_UCODE_TH1, sb + th1_off, th1_sz)) {
            return 0;
        }
    }

    /* 6. Load PFP, ME, and MEC microcode: Linux gfx_v11_0_init_microcode selects
     *    RS64 when pfp header_version_major == 2 and F32 when == 1 (gc_11_0_1). */
    if (pfp_img->hdr.header_version_major == 2u) {
        static const u32 k_pfp_stacks[2] = {PSP_FW_RS64_PFP_P0_STACK, PSP_FW_RS64_PFP_P1_STACK};
        static const u32 k_me_stacks[2] = {PSP_FW_RS64_ME_P0_STACK, PSP_FW_RS64_ME_P1_STACK};
        static const u32 k_mec_stacks[4] = {
            PSP_FW_RS64_MEC_P0_STACK,
            PSP_FW_RS64_MEC_P1_STACK,
            PSP_FW_RS64_MEC_P2_STACK,
            PSP_FW_RS64_MEC_P3_STACK,
        };
        s_regs.use_rs64 = 1;

        if (!psp_load_rs64_gfx("RS64_PFP", pfp_img, PSP_FW_RS64_PFP, k_pfp_stacks, 2u,
                               &s_rs64_pfp_start)) {
            return 0;
        }

        if (!psp_load_rs64_gfx("RS64_ME", me_img, PSP_FW_RS64_ME, k_me_stacks, 2u,
                               &s_rs64_me_start)) {
            return 0;
        }

        if (!psp_load_rs64_gfx("RS64_MEC", mec_img, PSP_FW_RS64_MEC, k_mec_stacks, 4u,
                               &s_rs64_mec_start)) {
            return 0;
        }
    } else if (pfp_img->hdr.header_version_major == 1u) {
        if (me_img->hdr.header_version_major != 1u || mec_img->hdr.header_version_major != 1u) {
            kprintf("  pspboot(phoenix): mismatched F32 headers (ME v%u.%u, MEC v%u.%u)\n",
                    me_img->hdr.header_version_major, me_img->hdr.header_version_minor,
                    mec_img->hdr.header_version_major, mec_img->hdr.header_version_minor);
            return 0;
        }

        if (!fw_file_sub_ok(pfp_img->hdr.header_size_bytes, pfp_img->hdr.ucode_array_offset_bytes,
                            pfp_img->hdr.ucode_size_bytes, pfp_img->file_size) ||
            !fw_file_sub_ok(me_img->hdr.header_size_bytes, me_img->hdr.ucode_array_offset_bytes,
                            me_img->hdr.ucode_size_bytes, me_img->file_size)) {
            kprintf("  pspboot(phoenix): F32 PFP/ME payload out of bounds\n");
            return 0;
        }

        s_regs.use_rs64 = 0;
        const u8 *pfp_p = (const u8 *)pfp_img->va + pfp_img->hdr.ucode_array_offset_bytes;
        const u8 *me_p = (const u8 *)me_img->va + me_img->hdr.ucode_array_offset_bytes;

        if (!psp_load_ip_bounce("CP_PFP", PSP_FW_CP_PFP, pfp_p, pfp_img->hdr.ucode_size_bytes)) {
            return 0;
        }

        if (!psp_load_ip_bounce("CP_ME", PSP_FW_CP_ME, me_p, me_img->hdr.ucode_size_bytes)) {
            return 0;
        }

        /* F32 MEC1: strip trailing jump table (jt_size * 4 B) per amdgpu_ucode_init_single_fw. */
        if (mec_img->file_size < sizeof(AmdGfxFwHdrV1)) {
            kprintf("  pspboot(phoenix): MEC v1 image too short\n");
            return 0;
        }

        AmdGfxFwHdrV1 mh;
        memcpy(&mh, mec_img->va, sizeof mh);

        if (mh.hdr.header_size_bytes < sizeof(AmdGfxFwHdrV1) ||
            !fw_file_sub_ok(mh.hdr.header_size_bytes, mh.hdr.ucode_array_offset_bytes,
                            mh.hdr.ucode_size_bytes, mec_img->file_size)) {
            kprintf("  pspboot(phoenix): F32 MEC v1 payload out of bounds\n");
            return 0;
        }

        u32 mec_sz = mh.hdr.ucode_size_bytes;

        u64 jt_bytes = (u64)mh.jt_size * 4ull;
        if (jt_bytes < (u64)mec_sz) {
            mec_sz -= (u32)jt_bytes;
        }

        const u8 *mec_p = (const u8 *)mec_img->va + mh.hdr.ucode_array_offset_bytes;
        if (!psp_load_ip_bounce("CP_MEC", PSP_FW_CP_MEC, mec_p, mec_sz)) {
            return 0;
        }
    } else {
        kprintf("  pspboot(phoenix): unsupported PFP header v%u.%u\n",
                pfp_img->hdr.header_version_major, pfp_img->hdr.header_version_minor);
        return 0;
    }

    /* 7. Load RLC v2.2 / v2.3 / v2.4 sub-blobs and RLC_G. */
    {
        const u8 *rb = (const u8 *)rlc_img->va;
        AmdRlcFwHdrV24 rh;
        memset(&rh, 0, sizeof rh);

        usize copy_sz = rlc_img->file_size < sizeof rh ? (usize)rlc_img->file_size : sizeof rh;
        if (copy_sz < sizeof(AmdCommonFwHdr)) {
            return 0;
        }

        memcpy(&rh, rb, copy_sz);

        u32 hsz = rh.hdr.header_size_bytes;
        if (rh.hdr.header_version_major != 2u || hsz > rlc_img->file_size) {
            kprintf("  pspboot(phoenix): unsupported RLC header v%u.%u\n",
                    rh.hdr.header_version_major, rh.hdr.header_version_minor);
            return 0;
        }

        /* Sub-blobs present in v2.1+ (CNTL/GPM/SRM), v2.2+ (IRAM/DRAM), v2.3+ (RLCP/RLCV). */
        struct {
            const char *tag;
            u32 fw_type;
            u32 off;
            u32 sz;
            u16 min_minor;
        } subs[] = {
            {"RLC_CNTL", PSP_FW_RLC_SRM_CNTL, rh.save_restore_list_cntl_offset_bytes,
             rh.save_restore_list_cntl_size_bytes, 1u},
            {"RLC_GPM", PSP_FW_RLC_GPM_MEM, rh.save_restore_list_gpm_offset_bytes,
             rh.save_restore_list_gpm_size_bytes, 1u},
            {"RLC_SRM", PSP_FW_RLC_SRM_MEM, rh.save_restore_list_srm_offset_bytes,
             rh.save_restore_list_srm_size_bytes, 1u},
            {"RLC_IRAM", PSP_FW_RLC_IRAM, rh.rlc_iram_ucode_offset_bytes,
             rh.rlc_iram_ucode_size_bytes, 2u},
            {"RLC_DRAM", PSP_FW_RLC_DRAM_BOOT, rh.rlc_dram_ucode_offset_bytes,
             rh.rlc_dram_ucode_size_bytes, 2u},
            {"RLC_P", PSP_FW_RLC_P, rh.rlcp_ucode_offset_bytes, rh.rlcp_ucode_size_bytes, 3u},
            {"RLC_V", PSP_FW_RLC_V, rh.rlcv_ucode_offset_bytes, rh.rlcv_ucode_size_bytes, 3u},
        };
        for (u32 i = 0; i < ARRAY_LEN(subs); i++) {
            if (rh.hdr.header_version_minor < subs[i].min_minor || !subs[i].sz) {
                continue;
            }

            if (!fw_file_sub_ok(hsz, subs[i].off, subs[i].sz, rlc_img->file_size)) {
                kprintf("  pspboot(phoenix): RLC %s out of bounds\n", subs[i].tag);
                return 0;
            }

            if (!psp_load_ip_bounce(subs[i].tag, subs[i].fw_type, rb + subs[i].off, subs[i].sz)) {
                return 0;
            }
        }

        if (!fw_file_sub_ok(hsz, rh.hdr.ucode_array_offset_bytes, rh.hdr.ucode_size_bytes,
                            rlc_img->file_size) ||
            !psp_load_ip_bounce("RLC_G", PSP_FW_RLC_G, rb + rh.hdr.ucode_array_offset_bytes,
                                rh.hdr.ucode_size_bytes)) {
            return 0;
        }
    }

    /* 8. Trigger RLC Autoload. */
    memset(&s_psp_cmd_tmp, 0, sizeof s_psp_cmd_tmp);
    s_psp_cmd_tmp.cmd_id = PSP_CMD_AUTOLOAD_RLC;

    if (!psp_submit_cmd("AUTOLOAD_RLC", &s_psp_cmd_tmp)) {
        kprintf("    PSP AUTOLOAD_RLC FAILED: status=0x%x\n", s_psp_cmd_tmp.resp.status);
        return 0;
    }

    /* 9. Power up GFX via SMU 13.0.4 EnableGfxImu (matching Linux smu_hw_init ->
     *    smu_set_gfx_imu_enable), disallow GFXOFF for direct MMIO, and wait for
     *    RLC autoload completion before touching GFXHUB 3.0.3 or GC 11.0.1. */
    if (!smu13_enable_gfx_imu()) {
        psp_mark_failed("SMU13 EnableGfxImu failed");
        return 0;
    }

    if (!smu13_disallow_gfxoff()) {
        psp_mark_failed("SMU13 DisallowGfxOff failed");
        return 0;
    }

    int rlc_ok = 0;
    u32 boot_st = 0;
    u64 t0 = time_us();
    for (;;) {
        boot_st = ip_r32(HWID_GC, 1, s_regs.rlc_bootload_status);
        if (boot_st != 0xFFFFFFFFu && (boot_st & RLC_BOOTLOAD_COMPLETE)) {
            rlc_ok = 1;
            break;
        }

        if (time_us() - t0 >= 500000ull) {
            break;
        }

        amdgpu_poll_pause(t0, 100u, &s_psp_fence);
    }
    u32 gfx_fb = ip_r32(HWID_GC, 0, s_regs.mc_vm_fb_loc_base);
    kprintf("    PSP(phoenix) AUTOLOAD_RLC + IMU: rlc=%s FB=0x%08x SDMA0_CRC=0x%08x "
            "RLC_STAT=0x%08x BOOT=0x%08x\n",
            rlc_ok ? "OK" : "TIMEOUT", gfx_fb, ip_r32(HWID_GC, 0, SDMA0_UCODE_CHECKSUM),
            ip_r32(HWID_GC, 1, GC_RLC_STAT), boot_st);

    if (!rlc_ok) {
        psp_mark_failed("Phoenix RLC autoload timeout");
        return 0;
    }

    s_psp_booted = 1;

    /* 10. Optionally load DCN 3.1.4 DMCUB firmware after GFX bring-up so a rejected
     *     optional DMCUB image can never disable GPU initialization. */
    AmdFwImage *dmcub_image = find_loaded_fw(AMDGPU_DMCUB_FW_FILE);

    if (dmcub_image && psp_load_dmub_image(dmcub_image, NULL) <= 0) {
        kprintf("  pspboot(phoenix): optional DMUB load failed; continuing without DMUB\n");
    }

    return 1;
}

/* Ensure DCN 3.1.4 DMCUB firmware is authenticated via PSP (covers kexec warm reloads
 * where amdgpu_pspboot_locked skipped the cold-boot firmware upload sequence). */
int amdgpu_psp_ensure_dmub(void)
{
    if (!s_hw_info.is_phoenix || s_psp_failed) {
        return 0;
    }

    if (s_psp_dmub_loaded) {
        return 1;
    }

    kmutex_lock(&s_gpu_mtx);

    if (s_psp_dmub_loaded) {
        kmutex_unlock(&s_gpu_mtx);
        return 1;
    }

    AmdFwImage *dmcub_image = find_loaded_fw(AMDGPU_DMCUB_FW_FILE);

    if (!dmcub_image) {
        amdgpu_fwload_locked();
        dmcub_image = find_loaded_fw(AMDGPU_DMCUB_FW_FILE);
    }

    if (!dmcub_image) {
        kprintf("  psp(dmub): %s not found in C:\\PetraOS\\firmware\\amdgpu\\\n",
                AMDGPU_DMCUB_FW_FILE);
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    u32 dmcub_offset = 0u;
    u32 dmcub_size = 0u;

    if (!psp_validate_dmub_image(dmcub_image, &dmcub_offset, &dmcub_size)) {
        kprintf("  psp(dmub): invalid %s header\n", AMDGPU_DMCUB_FW_FILE);
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    if (!psp_ring_create_km()) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    int load_result = psp_load_dmub_image(dmcub_image, &dmcub_size);

    if (load_result > 0) {
        kprintf("  psp(dmub): loaded %s (%u B) via PSP_FW_DMUB\n", AMDGPU_DMCUB_FW_FILE,
                dmcub_size);
    }

    kmutex_unlock(&s_gpu_mtx);
    return load_result > 0;
}

/* Caller holds s_gpu_mtx. */
int amdgpu_pspboot_locked(void)
{
    if (s_psp_failed) {
        kprintf("  pspboot: PSP previously failed; refusing retry until reboot\n");
        return 0;
    }

    if (s_psp_booted) {
        return 1;
    }

    if (!amdgpu_stage_init()) {
        kprintf("  pspboot: live BAR5/IP Discovery/BAR0 staging unavailable\n");
        return 0;
    }

    /* After kexec reload, GPU firmware is already running; skip PSP reload. */
    u32 sdma_crc = ip_r32(HWID_GC, 0, SDMA0_UCODE_CHECKSUM);

    int warm_ok = (sdma_crc != 0u && sdma_crc != 0xFFFFFFFFu);
    if (warm_ok && s_hw_info.is_phoenix) {
        u32 boot_st = ip_r32(HWID_GC, 1, s_regs.rlc_bootload_status);
        warm_ok = (boot_st != 0xFFFFFFFFu && (boot_st & RLC_BOOTLOAD_COMPLETE) != 0u);
    }

    if (warm_ok) {
        if (s_hw_info.is_phoenix) {
            if (!smu13_disallow_gfxoff()) {
                kprintf("  pspboot: warm-reload failed to disallow GFXOFF\n");
                return 0;
            }

            u32 isa = ip_r32(HWID_GC, 1, GC11_CP_MEC_ISA_CNTL);
            s_regs.use_rs64 =
                (isa != 0xFFFFFFFFu && (isa & CP_MEC_ISA_CNTL__ISA_MODE_MASK)) ? 1 : 0;
        }

        if (!amdgpu_setup_gart()) {
            kprintf("  pspboot: warm-reload failed to initialize GCVM/GART\n");
            return 0;
        }

        s_psp_booted = 1;
        return 1;
    }

    /* Phoenix APUs power up GFX/GFXHUB only after PSP RLC autoload + SMU EnableGfxImu
     * (Linux amdgpu_discovery IP order: GMC(MMHUB) -> PSP -> SMU -> GC(GFXHUB)). */
    if (s_hw_info.is_phoenix) {
        if (!amdgpu_pspboot_phoenix_locked()) {
            return 0;
        }

        if (!amdgpu_setup_gart()) {
            kprintf("  pspboot(phoenix): failed to initialize GFXHUB 3.0.3 GART\n");
            return 0;
        }

        return 1;
    }

    /* Navi 21: program GCVM/GART + fault redirect pages BEFORE PSP RLC autoload. */
    if (!amdgpu_setup_gart()) {
        kprintf("  pspboot: failed to initialize GCVM/GART\n");
        return 0;
    }

    if (!find_loaded_fw("sienna_cichlid_sos.bin")) {
        amdgpu_fwload_locked();
    }

    AmdFwImage *sos_img = find_loaded_fw("sienna_cichlid_sos.bin");
    AmdFwImage *smc_img = find_loaded_fw("sienna_cichlid_smc.bin");
    AmdFwImage *sdma_img = find_loaded_fw("sienna_cichlid_sdma.bin");
    AmdFwImage *rlc_img = find_loaded_fw("sienna_cichlid_rlc.bin");
    AmdFwImage *mec_img = find_loaded_fw("sienna_cichlid_mec.bin");
    AmdFwImage *pfp_img = find_loaded_fw("sienna_cichlid_pfp.bin");
    AmdFwImage *me_img = find_loaded_fw("sienna_cichlid_me.bin");
    AmdFwImage *ce_img = find_loaded_fw("sienna_cichlid_ce.bin");

    if (!sos_img || !sdma_img || !rlc_img) {
        kprintf("  pspboot: missing required sienna_cichlid_{sos,sdma,rlc}.bin\n");
        return 0;
    }

    kprintf("  PSP 11.0.7 bring-up (FB=0x%llx..0x%llx, stage MC=0x%llx):\n", s_fb_start, s_fb_end,
            stage_mc_addr(0));

    /* 1. Validate & parse sienna_cichlid_sos.bin v1.3 (kdb, spl, sys_drv, sos, toc). */
    if (sos_img->file_size < sizeof(AmdPspFwHdrV13)) {
        kprintf("  pspboot: SOS image too short (%llu B)\n", sos_img->file_size);
        return 0;
    }

    const u8 *sos_raw = (const u8 *)sos_img->va;
    AmdPspFwHdrV13 sh;
    memcpy(&sh, sos_raw, sizeof sh);

    if (sh.hdr.header_size_bytes < sizeof(AmdPspFwHdrV13) || sh.hdr.header_version_major != 1u ||
        sh.hdr.header_version_minor < 3u) {
        kprintf("  pspboot: unsupported SOS header v%u.%u (hdr_sz=%u)\n",
                sh.hdr.header_version_major, sh.hdr.header_version_minor, sh.hdr.header_size_bytes);
        return 0;
    }

    u64 sos_arr_off = sh.hdr.ucode_array_offset_bytes;
    u64 sos_uc_sz = sh.hdr.ucode_size_bytes;
    u64 sos_fsz = sos_img->file_size;
    u32 sys_sz = sh.sos.offset_bytes;
    u32 sos_sz = sh.sos.size_bytes;
    u32 toc_sz = sh.toc.size_bytes;
    u32 kdb_sz = sh.kdb.size_bytes;

    u32 spl_sz = sh.spl.size_bytes;
    if (!sos_sz || !fw_sos_sub_ok(sos_arr_off, 0ull, sys_sz, sos_uc_sz, sos_fsz) ||
        !fw_sos_sub_ok(sos_arr_off, sh.sos.offset_bytes, sos_sz, sos_uc_sz, sos_fsz) ||
        (toc_sz && !fw_sos_sub_ok(sos_arr_off, sh.toc.offset_bytes, toc_sz, sos_uc_sz, sos_fsz)) ||
        (kdb_sz && !fw_sos_sub_ok(sos_arr_off, sh.kdb.offset_bytes, kdb_sz, sos_uc_sz, sos_fsz)) ||
        (spl_sz && !fw_sos_sub_ok(sos_arr_off, sh.spl.offset_bytes, spl_sz, sos_uc_sz, sos_fsz))) {
        kprintf("  pspboot: SOS sub-image offset/size out of bounds (ucode=%llu file=%llu)\n",
                sos_uc_sz, sos_fsz);
        return 0;
    }

    const u8 *arr = sos_raw + sos_arr_off;
    const u8 *sys_p = arr;
    const u8 *sos_p = arr + sh.sos.offset_bytes;
    const u8 *toc_p = toc_sz ? (arr + sh.toc.offset_bytes) : NULL;
    const u8 *kdb_p = kdb_sz ? (arr + sh.kdb.offset_bytes) : NULL;
    const u8 *spl_p = spl_sz ? (arr + sh.spl.offset_bytes) : NULL;

    u32 sol0 = ip_r32(HWID_MP0, 0, MP0_C2PMSG_81);
    kprintf("    SOS v%u.%u: sys=%u sos=%u toc=%u kdb=%u spl=%u  initial C2P81=0x%08x\n",
            sh.hdr.header_version_major, sh.hdr.header_version_minor, sys_sz, sos_sz, toc_sz,
            kdb_sz, spl_sz, sol0);

    if (sol0 == 0) {
        if (kdb_p && !psp_bl_load_blob("kdb", kdb_p, kdb_sz, PSP_BL_LOAD_KDB, 0)) {
            return 0;
        }

        if (spl_p && !psp_bl_load_blob("spl", spl_p, spl_sz, PSP_BL_LOAD_SPL, 0)) {
            return 0;
        }

        if (sys_sz && !psp_bl_load_blob("sysdrv", sys_p, sys_sz, PSP_BL_LOAD_SYSDRV, 0)) {
            return 0;
        }

        if (!psp_bl_load_blob("sos", sos_p, sos_sz, PSP_BL_LOAD_SOSDRV, 1)) {
            return 0;
        }

        kprintf("    PSP SOS booted! C2P81=0x%08x C2P64=0x%08x\n",
                ip_r32(HWID_MP0, 0, MP0_C2PMSG_81), ip_r32(HWID_MP0, 0, MP0_C2PMSG_64));
    }

    /* 2. Create PSP KM (GPCOM) command ring. */
    if (!psp_ring_create_km()) {
        return 0;
    }

    kprintf("    PSP KM ring ready (C2P64=0x%08x)\n", ip_r32(HWID_MP0, 0, MP0_C2PMSG_64));

    /* 3. Load TOC to obtain exact TMR size needed for RLC autoload. */
    u32 tmr_sz = PSP_TMR_SIZE; /* default 4 MB */

    if (toc_p && toc_sz) {
        if ((u64)toc_sz > STAGE_PSP_PRI_SIZE) {
            kprintf("    PSP LOAD_TOC: TOC size %u exceeds %llu B staging limit\n", toc_sz,
                    STAGE_PSP_PRI_SIZE);
            return 0;
        }

        stage_memcpy_to_vram(STAGE_PSP_PRI_OFF, toc_p, toc_sz);
        amdgpu_hdp_flush();
        u64 toc_mc = stage_mc_addr(STAGE_PSP_PRI_OFF);
        memset(&s_psp_cmd_tmp, 0, sizeof s_psp_cmd_tmp);
        s_psp_cmd_tmp.cmd_id = PSP_CMD_LOAD_TOC;
        s_psp_cmd_tmp.cmd.load_toc.toc_phy_addr_lo = (u32)toc_mc;
        s_psp_cmd_tmp.cmd.load_toc.toc_phy_addr_hi = (u32)(toc_mc >> 32);
        s_psp_cmd_tmp.cmd.load_toc.toc_size = toc_sz;

        if (!psp_submit_cmd("LOAD_TOC", &s_psp_cmd_tmp)) {
            return 0;
        }

        if (s_psp_cmd_tmp.resp.tmr_size) {
            tmr_sz = s_psp_cmd_tmp.resp.tmr_size;
        }

        kprintf("    PSP LOAD_TOC: status=0x%x  tmr_size=%u KB\n", s_psp_cmd_tmp.resp.status,
                tmr_sz >> 10);
    }

    tmr_sz = (tmr_sz + (PSP_TMR_ALIGNMENT - 1u)) & ~(PSP_TMR_ALIGNMENT - 1u);
    if (tmr_sz > STAGE_PSP_TMR_MAX) {
        tmr_sz = (u32)STAGE_PSP_TMR_MAX;
    }

    u64 ipfw_cur = STAGE_PSP_IPFW_OFF;

    /* 4. Load SMU (PMFW) before TMR setup (Navi 21 centralized cstate). */
    if (smc_img) {
        const u8 *smc_pay = (const u8 *)smc_img->va + smc_img->hdr.ucode_array_offset_bytes;
        if (!psp_stage_and_load_ip("SMU", PSP_FW_SMU, smc_pay, smc_img->hdr.ucode_size_bytes,
                                   &ipfw_cur)) {
            return 0;
        }
    }

    /* 5. Setup PSP Trusted Memory Region (TMR) in 1 MB-aligned VRAM. */
    {
        u64 tmr_mc = stage_mc_addr(STAGE_PSP_TMR_OFF);
        u64 tmr_pa = stage_vram_pa(STAGE_PSP_TMR_OFF);
        memset(&s_psp_cmd_tmp, 0, sizeof s_psp_cmd_tmp);
        s_psp_cmd_tmp.cmd_id = PSP_CMD_SETUP_TMR;
        s_psp_cmd_tmp.cmd.setup_tmr.buf_phy_addr_lo = (u32)tmr_mc;
        s_psp_cmd_tmp.cmd.setup_tmr.buf_phy_addr_hi = (u32)(tmr_mc >> 32);
        s_psp_cmd_tmp.cmd.setup_tmr.buf_size = tmr_sz;
        s_psp_cmd_tmp.cmd.setup_tmr.tmr_flags = 2u; /* virt_phy_addr = 1 */
        s_psp_cmd_tmp.cmd.setup_tmr.system_phy_addr_lo = (u32)tmr_pa;
        s_psp_cmd_tmp.cmd.setup_tmr.system_phy_addr_hi = (u32)(tmr_pa >> 32);

        if (!psp_submit_cmd("SETUP_TMR", &s_psp_cmd_tmp)) {
            return 0;
        }

        kprintf("    PSP SETUP_TMR: MC=0x%llx PA=0x%llx sz=%u KB status=0x%x\n", tmr_mc, tmr_pa,
                tmr_sz >> 10, s_psp_cmd_tmp.resp.status);
    }

    /* 6. Load non-PSP IP firmwares (SDMA0, PFP, ME, CE, MEC, RLC sub-blobs, RLC_G). */
    {
        const u8 *sdma_pay = (const u8 *)sdma_img->va + sdma_img->hdr.ucode_array_offset_bytes;
        if (!psp_stage_and_load_ip("SDMA0", PSP_FW_SDMA0, sdma_pay, sdma_img->hdr.ucode_size_bytes,
                                   &ipfw_cur)) {
            return 0;
        }
    }

    if (pfp_img) {
        const u8 *p = (const u8 *)pfp_img->va + pfp_img->hdr.ucode_array_offset_bytes;
        if (!psp_stage_and_load_ip("CP_PFP", PSP_FW_CP_PFP, p, pfp_img->hdr.ucode_size_bytes,
                                   &ipfw_cur)) {
            return 0;
        }
    }

    if (me_img) {
        const u8 *p = (const u8 *)me_img->va + me_img->hdr.ucode_array_offset_bytes;
        if (!psp_stage_and_load_ip("CP_ME", PSP_FW_CP_ME, p, me_img->hdr.ucode_size_bytes,
                                   &ipfw_cur)) {
            return 0;
        }
    }

    if (ce_img) {
        const u8 *p = (const u8 *)ce_img->va + ce_img->hdr.ucode_array_offset_bytes;
        if (!psp_stage_and_load_ip("CP_CE", PSP_FW_CP_CE, p, ce_img->hdr.ucode_size_bytes,
                                   &ipfw_cur)) {
            return 0;
        }
    }

    if (mec_img) {
        /* Linux amdgpu_psp.c:2780-2784 skips CP_MEC1_JT/CP_MEC2_JT when RLC autoload is enabled. */
        if (mec_img->file_size < sizeof(AmdGfxFwHdrV1)) {
            kprintf("  pspboot: MEC image too short (%llu B)\n", mec_img->file_size);
            return 0;
        }

        AmdGfxFwHdrV1 mh;
        memcpy(&mh, mec_img->va, sizeof mh);

        if (mh.hdr.header_size_bytes < sizeof(AmdGfxFwHdrV1)) {
            kprintf("  pspboot: invalid MEC header size (%u B)\n", mh.hdr.header_size_bytes);
            return 0;
        }

        u32 msz = mh.hdr.ucode_size_bytes;

        u64 jt_bytes = (u64)mh.jt_size * 4ull;
        if (jt_bytes < (u64)msz) {
            msz -= (u32)jt_bytes;
        }

        const u8 *p = (const u8 *)mec_img->va + mh.hdr.ucode_array_offset_bytes;
        if (!psp_stage_and_load_ip("CP_MEC", PSP_FW_CP_MEC, p, msz, &ipfw_cur)) {
            return 0;
        }
    }

    {
        if (rlc_img->file_size < sizeof(AmdRlcFwHdrV24)) {
            kprintf("  pspboot: RLC image too short (%llu B)\n", rlc_img->file_size);
            return 0;
        }

        const u8 *rb = (const u8 *)rlc_img->va;
        AmdRlcFwHdrV24 rh;
        memcpy(&rh, rb, sizeof rh);

        if (rh.hdr.header_size_bytes < sizeof(AmdRlcFwHdrV24) ||
            rh.hdr.header_version_major != 2u || rh.hdr.header_version_minor < 4u) {
            kprintf("  pspboot: unsupported RLC header v%u.%u (hdr_sz=%u)\n",
                    rh.hdr.header_version_major, rh.hdr.header_version_minor,
                    rh.hdr.header_size_bytes);
            return 0;
        }

        static const struct {
            const char *tag;
            u32 fw_type;
        } k_rlc_info[10] = {
            {"RLC_CNTL", PSP_FW_RLC_SRM_CNTL},  {"RLC_GPM", PSP_FW_RLC_GPM_MEM},
            {"RLC_SRM", PSP_FW_RLC_SRM_MEM},    {"RLC_IRAM", PSP_FW_RLC_IRAM},
            {"RLC_DRAM", PSP_FW_RLC_DRAM_BOOT}, {"TAP_GLOB", PSP_FW_GLOBAL_TAP_DELAYS},
            {"TAP_SE0", PSP_FW_SE0_TAP_DELAYS}, {"TAP_SE1", PSP_FW_SE1_TAP_DELAYS},
            {"TAP_SE2", PSP_FW_SE2_TAP_DELAYS}, {"TAP_SE3", PSP_FW_SE3_TAP_DELAYS},
        };
        u32 rlc_off[10], rlc_sz[10];
        rlc_off[0] = rh.save_restore_list_cntl_offset_bytes;
        rlc_sz[0] = rh.save_restore_list_cntl_size_bytes;
        rlc_off[1] = rh.save_restore_list_gpm_offset_bytes;
        rlc_sz[1] = rh.save_restore_list_gpm_size_bytes;
        rlc_off[2] = rh.save_restore_list_srm_offset_bytes;
        rlc_sz[2] = rh.save_restore_list_srm_size_bytes;
        rlc_off[3] = rh.rlc_iram_ucode_offset_bytes;
        rlc_sz[3] = rh.rlc_iram_ucode_size_bytes;
        rlc_off[4] = rh.rlc_dram_ucode_offset_bytes;
        rlc_sz[4] = rh.rlc_dram_ucode_size_bytes;
        rlc_off[5] = rh.global_tap_delays_ucode_offset_bytes;
        rlc_sz[5] = rh.global_tap_delays_ucode_size_bytes;
        rlc_off[6] = rh.se0_tap_delays_ucode_offset_bytes;
        rlc_sz[6] = rh.se0_tap_delays_ucode_size_bytes;
        rlc_off[7] = rh.se1_tap_delays_ucode_offset_bytes;
        rlc_sz[7] = rh.se1_tap_delays_ucode_size_bytes;
        rlc_off[8] = rh.se2_tap_delays_ucode_offset_bytes;
        rlc_sz[8] = rh.se2_tap_delays_ucode_size_bytes;
        rlc_off[9] = rh.se3_tap_delays_ucode_offset_bytes;
        rlc_sz[9] = rh.se3_tap_delays_ucode_size_bytes;
        /* Validate all RLC v2.4 sub-image offsets/sizes before staging any blob. */
        for (u32 i = 0; i < ARRAY_LEN(k_rlc_info); i++) {
            if (rlc_sz[i] && !fw_file_sub_ok(rh.hdr.header_size_bytes, rlc_off[i], rlc_sz[i],
                                             rlc_img->file_size)) {
                kprintf("  pspboot: RLC %s out of bounds (off=%u sz=%u file=%llu)\n",
                        k_rlc_info[i].tag, rlc_off[i], rlc_sz[i], rlc_img->file_size);
                return 0;
            }
        }

        if (!fw_file_sub_ok(rh.hdr.header_size_bytes, rh.hdr.ucode_array_offset_bytes,
                            rh.hdr.ucode_size_bytes, rlc_img->file_size)) {
            kprintf("  pspboot: RLC_G out of bounds (off=%u sz=%u file=%llu)\n",
                    rh.hdr.ucode_array_offset_bytes, rh.hdr.ucode_size_bytes, rlc_img->file_size);
            return 0;
        }

        for (u32 i = 0; i < ARRAY_LEN(k_rlc_info); i++) {
            if (rlc_sz[i] && !psp_stage_and_load_ip(k_rlc_info[i].tag, k_rlc_info[i].fw_type,
                                                    rb + rlc_off[i], rlc_sz[i], &ipfw_cur)) {
                return 0;
            }
        }

        if (!psp_stage_and_load_ip("RLC_G", PSP_FW_RLC_G, rb + rh.hdr.ucode_array_offset_bytes,
                                   rh.hdr.ucode_size_bytes, &ipfw_cur)) {
            return 0;
        }
    }

    /* 7. Trigger RLC Autoload (distributes ucode to GC/SDMA engines!). */
    memset(&s_psp_cmd_tmp, 0, sizeof s_psp_cmd_tmp);
    s_psp_cmd_tmp.cmd_id = PSP_CMD_AUTOLOAD_RLC;

    if (!psp_submit_cmd("AUTOLOAD_RLC", &s_psp_cmd_tmp)) {
        kprintf("    PSP AUTOLOAD_RLC FAILED: status=0x%x\n", s_psp_cmd_tmp.resp.status);
        return 0;
    }

    amdgpu_sleep_ms(20u, &s_psp_fence);
    s_psp_booted = 1;
    kprintf("    PSP AUTOLOAD_RLC: status=0x%x | SDMA0_CRC=0x%08x  RLC_STAT=0x%08x  SMU90=0x%08x\n",
            s_psp_cmd_tmp.resp.status, ip_r32(HWID_GC, 0, SDMA0_UCODE_CHECKSUM),
            ip_r32(HWID_GC, 1, GC_RLC_STAT), ip_r32(HWID_MP1, 0, MP1_C2PMSG_90));
    return 1;
}

int amdgpu_cmd_pspboot(void)
{
    int already_held = (s_gpu_mtx.owner == g_thread);
    if (!already_held) {
        kmutex_lock(&s_gpu_mtx);
    }

    int r = amdgpu_pspboot_locked();

    if (!already_held) {
        kmutex_unlock(&s_gpu_mtx);
    }

    return r;
}

int amdgpu_flush_gcvm_tlb(u32 vmid)
{
    amdgpu_hdp_flush();
    ip_w32(HWID_GC, 0, s_regs.vm_inv_eng0_range_lo, 0xFFFFFFFFu);
    ip_w32(HWID_GC, 0, s_regs.vm_inv_eng0_range_hi,
           GCVM_INVALIDATE_ENG0_ADDR_RANGE_HI32__LOGI_PAGE_ADDR_RANGE_HI5_MASK);
    u32 req = (1u << (vmid & 15u)) | GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PTES_MASK |
              GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE0_MASK |
              GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE1_MASK |
              GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE2_MASK |
              GCVM_INVALIDATE_ENG0_REQ__INVALIDATE_L1_PTES_MASK;
    ip_w32(HWID_GC, 0, s_regs.vm_inv_eng0_req, req);
    u64 t0 = time_us();
    for (;;) {
        u32 ack = ip_r32(HWID_GC, 0, s_regs.vm_inv_eng0_ack);
        if (ack != 0xFFFFFFFFu && (ack & (1u << (vmid & 15u)))) {
            return 1;
        }

        if (time_us() - t0 >= 100000ull) {
            break;
        }

        amdgpu_poll_pause(t0, 100u, &s_gart_ready);
    }
    kprintf("    GCVM TLB flush timeout (vmid=%u ACK=0x%08x)\n", vmid,
            ip_r32(HWID_GC, 0, s_regs.vm_inv_eng0_ack));
    return 0;
}

/* Latch any pending hardware VM L2 fault into s_vmid_fault[vmid] and clear
   the hardware latch so subsequent faults on other VMIDs are not masked. */
static void amdgpu_capture_hw_fault(void)
{
    if (!s_mmio) {
        return;
    }

    /* GFX11 fast GRBM interface requires a dummy read before FAULT_STATUS (gmc_v11_0.c). */
    if (s_regs.is_gfx11) {
        (void)ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS);
    }

    u32 st = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS);
    if (!st || st == 0xFFFFFFFFu) {
        return;
    }

    u32 lo = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_ADDR_LO32);
    u32 hi = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_ADDR_HI32);
    u64 faddr = (((u64)hi << 32) | (u64)lo) << 12;

    u32 vmid = (st >> GCVM_L2_PROTECTION_FAULT_STATUS__VMID__SHIFT) & 0xFu;
    if (vmid < 8u && !s_vmid_fault[vmid].valid) {
        s_vmid_fault[vmid].valid = 1;
        s_vmid_fault[vmid].status = st;
        s_vmid_fault[vmid].vmid = vmid;
        s_vmid_fault[vmid].fault_addr = faddr;
        s_last_fault_vmid = vmid;
        kprintf("amdgpu: GCVM L2 fault vmid=%u addr=0x%012llx status=0x%08x (cid=0x%x walker=%u "
                "perm=0x%x map=%u rw=%u)\n",
                vmid, faddr, st, (st >> GCVM_L2_PROTECTION_FAULT_STATUS__CID__SHIFT) & 0x1FFu,
                (st >> GCVM_L2_PROTECTION_FAULT_STATUS__WALKER_ERROR__SHIFT) & 7u,
                (st >> GCVM_L2_PROTECTION_FAULT_STATUS__PERMISSION_FAULTS__SHIFT) & 0xFu,
                (st >> GCVM_L2_PROTECTION_FAULT_STATUS__MAPPING_ERROR__SHIFT) & 1u,
                (st >> GCVM_L2_PROTECTION_FAULT_STATUS__RW__SHIFT) & 1u);
    }

    u32 fc = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_CNTL);
    ip_w32(HWID_GC, 0, GC_VM_L2_FAULT_CNTL, fc | GCVM_FAULT_CNTL_CLEAR);
}

int amdgpu_vmid_set_pd(u32 vmid, u64 pdb2_pa)
{
    if (!s_gart_ready || !pdb2_pa || vmid < 1u || vmid >= 8u) {
        return 0;
    }

    amdgpu_capture_hw_fault();
    memset(&s_vmid_fault[vmid], 0, sizeof s_vmid_fault[vmid]);
    /* 4-level GFX10.3/GFX11 GPUVM (PDB2->PDB1->PDB0->PTB) rooted in snooped host DMA RAM.
       GCVM_CONTEXT{vmid}_CNTL: ENABLE=1, DEPTH=3 (4 levels), BLOCK_SIZE=0 (4 KB PTB),
       RETRY=0 (report faults immediately), all 7 protection fault defaults enabled;
       RMW preserves upper reset bits (0x01800000 on GFXHUB 3.0 per gfxhub_v3_0_setup_vmid_config).
     */
    u64 ptb = (pdb2_pa & GPU_PTE_ADDR_MASK) | GPU_PTE_VALID | GPU_PTE_SYSTEM | GPU_PTE_SNOOPED;
    u32 cur_cntl = ip_r32(HWID_GC, 0, s_regs.vm_ctx0_cntl + vmid);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_ptb_lo + 2u * vmid, (u32)ptb);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_ptb_hi + 2u * vmid, (u32)(ptb >> 32));
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_start_lo + 2u * vmid, 0u);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_start_hi + 2u * vmid, 0u);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_end_lo + 2u * vmid, 0xFFFFFFFFu);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_end_hi + 2u * vmid,
           GCVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32__LOGICAL_PAGE_NUMBER_HI4_MASK);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_cntl + vmid,
           (cur_cntl & ~GCVM_CTX_CNTL_LOW_MASK) | GCVM_CTX_CNTL_4LEVEL);

    s_vmid_pdb2_pa[vmid] = pdb2_pa;
    s_vmid_dirty[vmid] = 1;
    return amdgpu_flush_gcvm_tlb(vmid);
}

int amdgpu_vmid_set_empty_pd(u32 vmid)
{
    if (!s_gart_ready || vmid < 1u || vmid >= 8u) {
        return 1;
    }

    if (!s_empty_pd_va) {
        s_empty_pd_va = dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &s_empty_pd_pa);
        if (!s_empty_pd_va) {
            return 0;
        }

        amdgpu_clflush_pt_range(s_empty_pd_va, GPU_PAGE_SIZE);
    }

    return amdgpu_vmid_set_pd(vmid, s_empty_pd_pa);
}

int amdgpu_vmid_disable(u32 vmid)
{
    if (!s_gart_ready || vmid < 1u || vmid >= 8u) {
        return 1;
    }

    amdgpu_capture_hw_fault();
    memset(&s_vmid_fault[vmid], 0, sizeof s_vmid_fault[vmid]);
    u32 cur_cntl = ip_r32(HWID_GC, 0, s_regs.vm_ctx0_cntl + vmid);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_cntl + vmid, cur_cntl & ~GCVM_CTX_CNTL_LOW_MASK);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_ptb_lo + 2u * vmid, 0u);
    ip_w32(HWID_GC, 0, s_regs.vm_ctx0_ptb_hi + 2u * vmid, 0u);
    s_vmid_pdb2_pa[vmid] = 0;
    s_vmid_dirty[vmid] = 0;
    return amdgpu_flush_gcvm_tlb(vmid);
}

void amdgpu_query_vm_fault_vmid(u32 vmid, PetraGpuVmFaultAbi *out, int clear)
{
    if (!out) {
        return;
    }

    memset(out, 0, sizeof *out);

    if (!s_mmio || vmid >= 8u) {
        return;
    }

    amdgpu_capture_hw_fault();

    if (s_vmid_fault[vmid].valid) {
        out->status = s_vmid_fault[vmid].status;
        out->vmid = s_vmid_fault[vmid].vmid;
        out->fault_addr = s_vmid_fault[vmid].fault_addr;

        if (clear) {
            memset(&s_vmid_fault[vmid], 0, sizeof s_vmid_fault[vmid]);
        }
    }
}

void amdgpu_query_vm_fault(PetraGpuVmFaultAbi *out, int clear)
{
    if (!out) {
        return;
    }

    memset(out, 0, sizeof *out);

    if (!s_mmio) {
        return;
    }

    amdgpu_capture_hw_fault();

    u32 pick =
        (s_last_fault_vmid < 8u && s_vmid_fault[s_last_fault_vmid].valid) ? s_last_fault_vmid : 8u;
    if (pick >= 8u) {
        for (u32 v = 0; v < 8u; v++) {
            if (s_vmid_fault[v].valid) {
                pick = v;
                break;
            }
        }
    }

    if (pick < 8u) {
        out->status = s_vmid_fault[pick].status;
        out->vmid = s_vmid_fault[pick].vmid;
        out->fault_addr = s_vmid_fault[pick].fault_addr;
    }

    if (clear) {
        memset(s_vmid_fault, 0, sizeof s_vmid_fault);
    }
}

int amdgpu_setup_gart(void)
{
    if (!amdgpu_stage_init()) {
        return 0;
    }

    s_gart_size = 512ull << 20; /* 512 MB = 131072 * 4 KB PTEs (1 MB) */
    if (s_fb_start >= s_gart_size) {
        s_gart_start = 0ull;
    } else {
        s_gart_start = (s_fb_end + 1ull + s_gart_size - 1ull) & ~(s_gart_size - 1ull);
    }

    u64 gart_end = s_gart_start + s_gart_size - 1ull;

    if (!s_gart_ready) {
        stage_zero_vram(STAGE_GART_PT_OFF, (usize)((s_gart_size / GPU_PAGE_SIZE) * 8ull));
        stage_zero_vram(STAGE_ZERO_OFF, (usize)STAGE_ZERO_SIZE);
        amdgpu_hdp_flush();

        /* Keep VBIOS FB_LOCATION_BASE/TOP untouched on Navi 21 so UEFI GOP scanout stays active.
         * On Phoenix APUs, DCN scans out via MMHUB; if GFXHUB woke up with FB_LOCATION=0,
         * mirror MMHUB's FB_LOCATION/FB_OFFSET into GFXHUB 3.0.3. */
        if (s_regs.is_gfx11 && ip_r32(HWID_GC, 0, s_regs.mc_vm_fb_loc_top) == 0u) {
            ip_w32(HWID_GC, 0, s_regs.mc_vm_fb_loc_base, (u32)(s_fb_start >> 24));
            ip_w32(HWID_GC, 0, s_regs.mc_vm_fb_loc_top, (u32)(s_fb_end >> 24));
            ip_w32(HWID_GC, 0, s_regs.mc_vm_fb_offset, (u32)(s_vram_base_off >> 24));
        }

        ip_w32(HWID_GC, 0, s_regs.mc_vm_agp_base, 0u);
        ip_w32(HWID_GC, 0, s_regs.mc_vm_agp_bot, GCMC_VM_AGP_BOT__AGP_BOT_MASK);
        ip_w32(HWID_GC, 0, s_regs.mc_vm_agp_top, 0u);
        ip_w32(HWID_GC, 0, s_regs.mc_vm_sys_aper_lo, (u32)(s_fb_start >> 18));
        ip_w32(HWID_GC, 0, s_regs.mc_vm_sys_aper_hi, (u32)(s_fb_end >> 18));

        /* Redirect system-aperture and VM protection faults to dedicated scratch pages
           (Linux gfxhub_v2_1.c / gfxhub_v3_0_3.c) so faulting writes never touch host RAM or GOP
           FB. */
        stage_zero_vram(STAGE_VM_SCRATCH_OFF, GPU_PAGE_SIZE);
        u64 sys_def_pa = stage_vram_pa(STAGE_VM_SCRATCH_OFF);
        ip_w32(HWID_GC, 0, s_regs.mc_vm_sys_aper_def_lsb, (u32)(sys_def_pa >> 12));
        ip_w32(HWID_GC, 0, s_regs.mc_vm_sys_aper_def_msb, (u32)(sys_def_pa >> 44));

        if (!s_dummy_fault_va) {
            s_dummy_fault_va = dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &s_dummy_fault_pa);
            if (!s_dummy_fault_va) {
                return 0;
            }
        }

        if (!s_empty_pd_va) {
            s_empty_pd_va = dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &s_empty_pd_pa);
            if (!s_empty_pd_va) {
                return 0;
            }

            amdgpu_clflush_pt_range(s_empty_pd_va, GPU_PAGE_SIZE);
        }

        ip_w32(HWID_GC, 0, GC_VM_L2_FAULT_DEF_LO32, (u32)(s_dummy_fault_pa >> 12));
        ip_w32(HWID_GC, 0, GC_VM_L2_FAULT_DEF_HI32, (u32)(s_dummy_fault_pa >> 44));
        u32 fc2 = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_CNTL2);
        ip_w32(HWID_GC, 0, GC_VM_L2_FAULT_CNTL2,
               fc2 | GCVM_L2_PROTECTION_FAULT_CNTL2__ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY_MASK);

        /* Enable default-page redirect on VM faults so shader/memory client faults log
           FAULT_STATUS and land on s_dummy_fault_pa. On GFX11, also disable CPG halt
           on UTCL1 error (gfxhub_v3_0_set_fault_enable_default). */
        if (s_regs.is_gfx11) {
            u32 cpd = ip_r32(HWID_GC, 0, GC_CP_DEBUG);
            ip_w32(HWID_GC, 0, GC_CP_DEBUG, cpd | CP_DEBUG_UTCL1_HALT_DIS);
        }

        u32 fc1 = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_CNTL);
        fc1 &= ~(GCVM_L2_PROTECTION_FAULT_CNTL__CRASH_ON_NO_RETRY_FAULT_MASK |
                 GCVM_L2_PROTECTION_FAULT_CNTL__CRASH_ON_RETRY_FAULT_MASK);
        fc1 |= GCVM_FAULT_CNTL_DEFAULT_EN;
        ip_w32(HWID_GC, 0, GC_VM_L2_FAULT_CNTL, fc1);

        u64 pt_base = stage_vram_pa(STAGE_GART_PT_OFF) | GPU_PTE_VALID;
        ip_w32(HWID_GC, 0, s_regs.vm_ctx0_ptb_lo, (u32)pt_base);
        ip_w32(HWID_GC, 0, s_regs.vm_ctx0_ptb_hi, (u32)(pt_base >> 32));
        ip_w32(HWID_GC, 0, s_regs.vm_ctx0_start_lo, (u32)(s_gart_start >> 12));
        ip_w32(HWID_GC, 0, s_regs.vm_ctx0_start_hi, (u32)(s_gart_start >> 44));
        ip_w32(HWID_GC, 0, s_regs.vm_ctx0_end_lo, (u32)(gart_end >> 12));
        ip_w32(HWID_GC, 0, s_regs.vm_ctx0_end_hi, (u32)(gart_end >> 44));

        /* L1 TLB & L2 Cache control (Linux gfxhub_v2_1.c / gfxhub_v3_0.c: MTYPE_UC, ECO_BITS=0). */
        u32 l1 = ip_r32(HWID_GC, 0, s_regs.mc_vm_l1_tlb_cntl);
        l1 &= ~(L1_TLB_SYS_UNMAPPED_MASK | L1_TLB_ECO_BITS_MASK | L1_TLB_MTYPE_MASK);
        l1 |= L1_TLB_ENABLE | L1_TLB_SYS_ACCESS_NOT_IN_SYS | L1_TLB_ENABLE_ADV_DRV |
              (GPU_MTYPE_UC << L1_TLB_MTYPE_SHIFT);
        ip_w32(HWID_GC, 0, s_regs.mc_vm_l1_tlb_cntl, l1);

        u32 l2 = ip_r32(HWID_GC, 0, GC_VM_L2_CNTL);
        l2 &= ~(GCVM_L2_CNTL__ENABLE_L2_FRAGMENT_PROCESSING_MASK |
                GCVM_L2_CNTL__PDE_FAULT_CLASSIFICATION_MASK |
                GCVM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE_MASK |
                GCVM_L2_CNTL__IDENTITY_MODE_FRAGMENT_SIZE_MASK);
        l2 |= GCVM_L2_CNTL__ENABLE_L2_CACHE_MASK |
              GCVM_L2_CNTL__ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY_MASK |
              (1u << GCVM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE__SHIFT);
        ip_w32(HWID_GC, 0, GC_VM_L2_CNTL, l2);

        u32 l2c2 = ip_r32(HWID_GC, 0, GC_VM_L2_CNTL2);
        ip_w32(HWID_GC, 0, GC_VM_L2_CNTL2,
               l2c2 | GCVM_L2_CNTL2__INVALIDATE_ALL_L1_TLBS_MASK |
                   GCVM_L2_CNTL2__INVALIDATE_L2_CACHE_MASK);

        /* GCVM_L2_CNTL3/4/5 (critical: CNTL4 reset default has VMC_TAP_*_PHYSICAL=1!). */
        u32 l2c3 = (mmGCVM_L2_CNTL3_DEFAULT & ~(GCVM_L2_CNTL3__BANK_SELECT_MASK |
                                                GCVM_L2_CNTL3__L2_CACHE_BIGK_FRAGMENT_SIZE_MASK)) |
                   9u | (6u << GCVM_L2_CNTL3__L2_CACHE_BIGK_FRAGMENT_SIZE__SHIFT);
        u32 l2c4 = mmGCVM_L2_CNTL4_DEFAULT & ~(GCVM_L2_CNTL4__VMC_TAP_PDE_REQUEST_PHYSICAL_MASK |
                                               GCVM_L2_CNTL4__VMC_TAP_PTE_REQUEST_PHYSICAL_MASK);
        u32 l2c5 = mmGCVM_L2_CNTL5_DEFAULT & ~GCVM_L2_CNTL5__L2_CACHE_SMALLK_FRAGMENT_SIZE_MASK;
        ip_w32(HWID_GC, 0, GC_VM_L2_CNTL3, l2c3);
        ip_w32(HWID_GC, 0, GC_VM_L2_CNTL4, l2c4);
        ip_w32(HWID_GC, 0, s_regs.vm_l2_cntl5, l2c5);

        /* Disable identity aperture on GFXHUB 2.1 (not present on GFXHUB 3.0.3). */
        if (s_regs.has_vm_id_aper) {
            ip_w32(HWID_GC, 0, GC_VM_L2_ID_APER_LO_LO32, 0xFFFFFFFFu);
            ip_w32(HWID_GC, 0, GC_VM_L2_ID_APER_LO_HI32,
                   GCVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32__LOGICAL_PAGE_NUMBER_HI4_MASK);
            ip_w32(HWID_GC, 0, GC_VM_L2_ID_APER_HI_LO32, 0u);
            ip_w32(HWID_GC, 0, GC_VM_L2_ID_APER_HI_HI32, 0u);
            ip_w32(HWID_GC, 0, GC_VM_L2_ID_PHYS_OFF_LO32, 0u);
            ip_w32(HWID_GC, 0, GC_VM_L2_ID_PHYS_OFF_HI32, 0u);
        }

        u32 c0 = ip_r32(HWID_GC, 0, s_regs.vm_ctx0_cntl);
        c0 &= ~(GCVM_CONTEXT0_CNTL__PAGE_TABLE_DEPTH_MASK |
                GCVM_CONTEXT0_CNTL__RETRY_PERMISSION_OR_INVALID_PAGE_FAULT_MASK);
        c0 |= GCVM_CONTEXT0_CNTL__ENABLE_CONTEXT_MASK; /* ENABLE_CONTEXT=1, DEPTH=0 (1-level) */
        ip_w32(HWID_GC, 0, s_regs.vm_ctx0_cntl, c0);

        /* Pre-program VMID 1..7 context config and all 18 invalidation engine ranges
           (matches Linux gfxhub_v3_0_setup_vmid_config / gfxhub_v3_0_program_invalidation). */
        if (s_regs.is_gfx11) {
            u64 empty_ptb = (s_empty_pd_pa & GPU_PTE_ADDR_MASK) | GPU_PTE_VALID | GPU_PTE_SYSTEM |
                            GPU_PTE_SNOOPED;
            for (u32 v = 1u; v < 8u; v++) {
                u32 cv = ip_r32(HWID_GC, 0, s_regs.vm_ctx0_cntl + v);
                ip_w32(HWID_GC, 0, s_regs.vm_ctx0_ptb_lo + 2u * v, (u32)empty_ptb);
                ip_w32(HWID_GC, 0, s_regs.vm_ctx0_ptb_hi + 2u * v, (u32)(empty_ptb >> 32));
                ip_w32(HWID_GC, 0, s_regs.vm_ctx0_start_lo + 2u * v, 0u);
                ip_w32(HWID_GC, 0, s_regs.vm_ctx0_start_hi + 2u * v, 0u);
                ip_w32(HWID_GC, 0, s_regs.vm_ctx0_end_lo + 2u * v, 0xFFFFFFFFu);
                ip_w32(HWID_GC, 0, s_regs.vm_ctx0_end_hi + 2u * v,
                       GCVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32__LOGICAL_PAGE_NUMBER_HI4_MASK);
                ip_w32(HWID_GC, 0, s_regs.vm_ctx0_cntl + v,
                       (cv & ~GCVM_CTX_CNTL_LOW_MASK) | GCVM_CTX_CNTL_4LEVEL);
            }
            for (u32 eng = 0; eng < 18u; eng++) {
                ip_w32(HWID_GC, 0, s_regs.vm_inv_eng0_range_lo + 2u * eng, 0xFFFFFFFFu);
                ip_w32(HWID_GC, 0, s_regs.vm_inv_eng0_range_hi + 2u * eng,
                       GCVM_INVALIDATE_ENG0_ADDR_RANGE_HI32__LOGI_PAGE_ADDR_RANGE_HI5_MASK);
            }
        }

        /* Allocate persistent 4 KB Host RAM SDMA fence page at top of GART (strict PCIe ordering).
         */
        if (!s_host_fence_va) {
            s_host_fence_va =
                (volatile u32 *)dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &s_host_fence_pa);
            if (!s_host_fence_va) {
                return 0;
            }
        }

        u64 fence_gart_off = s_gart_size - GPU_PAGE_SIZE;
        s_host_fence_gva = s_gart_start + fence_gart_off;
        volatile u64 *ptes = (volatile u64 *)(s_stage_cpu + STAGE_GART_PT_OFF);
        ptes[fence_gart_off / GPU_PAGE_SIZE] =
            (s_host_fence_pa & GPU_PTE_ADDR_MASK) | GPU_PTE_VALID | GPU_PTE_SYSTEM |
            GPU_PTE_SNOOPED | GPU_PTE_READ | GPU_PTE_WRITE | GPU_PTE_MTYPE_NV10(GPU_MTYPE_UC);

        /* Program all 18 invalidation engine address ranges. */
        for (u32 eng = 0; eng < 18u; eng++) {
            ip_w32(HWID_GC, 0, s_regs.vm_inv_eng0_range_lo + eng * 2u, 0xFFFFFFFFu);
            ip_w32(HWID_GC, 0, s_regs.vm_inv_eng0_range_hi + eng * 2u,
                   GCVM_INVALIDATE_ENG0_ADDR_RANGE_HI32__LOGI_PAGE_ADDR_RANGE_HI5_MASK);
        }

        amdgpu_flush_gcvm_tlb(0);
        s_gart_ready = 1;
    }

    return 1;
}

int amdgpu_gart_map_dma(u64 gart_off, u64 host_pa, u64 npages, int writable)
{
    volatile u64 *ptes = (volatile u64 *)(s_stage_cpu + STAGE_GART_PT_OFF);
    u64 start_idx = gart_off / GPU_PAGE_SIZE;
    /* System RAM GART PTEs use GPU_MTYPE_UC so GPU L2 never buffers PCIe transfers.
       GPU_PTE_EXE (AMDGPU_PTE_EXECUTABLE) is required on GFX10.3 for CP IB fetches. */
    u64 flags = GPU_PTE_VALID | GPU_PTE_SYSTEM | GPU_PTE_SNOOPED | GPU_PTE_EXE | GPU_PTE_READ |
                (writable ? GPU_PTE_WRITE : 0ull) | GPU_PTE_MTYPE_NV10(GPU_MTYPE_UC);
    for (u64 i = 0; i < npages; i++) {
        ptes[start_idx + i] = ((host_pa + i * GPU_PAGE_SIZE) & GPU_PTE_ADDR_MASK) | flags;
    }
    return amdgpu_flush_gcvm_tlb(0);
}

#if AMDGPU_DIAG
static int amdgpu_gart_map_host(u64 gart_off, u64 host_pa, u64 npages)
{
    return amdgpu_gart_map_dma(gart_off, host_pa, npages, 1);
}
#endif

int amdgpu_gart_map_user(u64 gart_off, u64 *as, u64 user_va, u64 npages)
{
    if (gart_off > s_gart_size - GPU_PAGE_SIZE ||
        npages > (s_gart_size - GPU_PAGE_SIZE - gart_off) / GPU_PAGE_SIZE) {
        return 0;
    }

    volatile u64 *ptes = (volatile u64 *)(s_stage_cpu + STAGE_GART_PT_OFF);
    u64 start_idx = gart_off / GPU_PAGE_SIZE;
    u64 flags = GPU_PTE_VALID | GPU_PTE_SYSTEM | GPU_PTE_SNOOPED | GPU_PTE_EXE | GPU_PTE_READ |
                GPU_PTE_WRITE | GPU_PTE_MTYPE_NV10(GPU_MTYPE_UC);
    for (u64 i = 0; i < npages; i++) {
        u64 hpa = vm_virt_to_phys(as, user_va + i * PAGE_SIZE);
        if (!hpa) {
            for (u64 j = 0; j < i; j++) {
                ptes[start_idx + j] = 0ull;
            }
            return amdgpu_flush_gcvm_tlb(0) ? 0 : -1;
        }

        ptes[start_idx + i] = (hpa & GPU_PTE_ADDR_MASK) | flags;
    }

    if (!amdgpu_flush_gcvm_tlb(0)) {
        for (u64 j = 0; j < npages; j++) {
            ptes[start_idx + j] = 0ull;
        }
        return -1;
    }

    return 1;
}

int amdgpu_gart_unmap(u64 gart_off, u64 npages)
{
    if (!s_gart_ready || !npages) {
        return 1;
    }

    if (gart_off > s_gart_size - GPU_PAGE_SIZE ||
        npages > (s_gart_size - GPU_PAGE_SIZE - gart_off) / GPU_PAGE_SIZE) {
        return 0;
    }

    volatile u64 *ptes = (volatile u64 *)(s_stage_cpu + STAGE_GART_PT_OFF);
    u64 start_idx = gart_off / GPU_PAGE_SIZE;
    for (u64 i = 0; i < npages; i++) {
        ptes[start_idx + i] = 0ull;
    }
    return amdgpu_flush_gcvm_tlb(0);
}

static void sdma0_push(u32 dw)
{
    volatile u32 *ring = (volatile u32 *)(s_stage_cpu + STAGE_SDMA_RING_OFF);
    ring[s_sdma_wptr & STAGE_SDMA_RING_MASK] = dw;
    s_sdma_wptr++;
}

static void sdma0_emit_gcr(u32 gcr_cntl)
{
    /* SDMA 5.2 GCR_REQ packet (Linux sdma_v5_2_ring_emit_mem_sync / navi10_sdma_pkt_open.h). */
    sdma0_push(SDMA_OP_GCR_REQ);
    sdma0_push(0u);
    sdma0_push((gcr_cntl & SDMA_PKT_GCR_REQ_PAYLOAD2_gcr_control_15_0_mask) << 16);
    sdma0_push((gcr_cntl >> 16) & SDMA_PKT_GCR_REQ_PAYLOAD3_gcr_control_18_16_mask);
    sdma0_push(0u);
}

static void sdma0_commit(void)
{
    while (s_sdma_wptr & 0xFu) {
        sdma0_push(0u); /* 16-dw align (sdma_v5_2) */
    }
    u64 wptr_bytes = s_sdma_wptr << 2;
    volatile u64 *wptr_wb = (volatile u64 *)(s_stage_cpu + STAGE_SDMA_WB_OFF + 0x40);
    /* Order ring writes before wptr_wb, then flush both through HDP once before doorbell. */
    _mm_sfence();
    *wptr_wb = wptr_bytes;
    amdgpu_hdp_flush();
    amdgpu_write_doorbell64(AMD_DB_SDMA0_IDX, wptr_bytes);
    s_sdma_committed = s_sdma_wptr;
}

/* Ensure at least needed_dw dwords (+ headroom for commit align/fence) are free in
   the 16 KB SDMA0 ring so back-to-back copies can never overwrite unread packets.
   Returns 1 if space is available, 0 on timeout or process kill. */
static int sdma0_ensure_space(u32 needed_dw)
{
    if (s_sdma_failed || needed_dw + 64u >= STAGE_SDMA_RING_DW) {
        return 0;
    }

    u32 wptr_mod = (u32)(s_sdma_wptr & STAGE_SDMA_RING_MASK);

    u32 used = (wptr_mod - s_sdma_rptr_cached) & STAGE_SDMA_RING_MASK;
    if (used + needed_dw + 64u < STAGE_SDMA_RING_DW) {
        return 1;
    }

    volatile u64 *rptr_wb = (volatile u64 *)(s_stage_cpu + STAGE_SDMA_WB_OFF + 0x00);
    u64 t0 = time_us();
    for (;;) {
        amdgpu_hdp_invalidate();
        /* SDMA 5.2 RPTR writeback and register are byte offsets; >> 2 converts to dwords. */
        u32 rptr_dw = (u32)((*rptr_wb >> 2) & STAGE_SDMA_RING_MASK);
        wptr_mod = (u32)(s_sdma_wptr & STAGE_SDMA_RING_MASK);

        used = (wptr_mod - rptr_dw) & STAGE_SDMA_RING_MASK;
        if (used + needed_dw + 64u >= STAGE_SDMA_RING_DW) {
            u32 mm_rptr = ip_r32(HWID_GC, 0, SDMA0_GFX_RB_RPTR);
            if (mm_rptr != 0xFFFFFFFFu) {
                rptr_dw = (mm_rptr >> 2) & STAGE_SDMA_RING_MASK;
                used = (wptr_mod - rptr_dw) & STAGE_SDMA_RING_MASK;
            }
        }

        s_sdma_rptr_cached = rptr_dw;

        if (used + needed_dw + 64u < STAGE_SDMA_RING_DW) {
            return 1;
        }

        if (s_sdma_wptr != s_sdma_committed) {
            sdma0_commit();
        }

        u64 dt = time_us() - t0;
        if (dt >= 5000000ull) {
            kprintf("amdgpu: sdma0_ensure_space(%u dw) timeout (wptr=%llu rptr=%u)\n", needed_dw,
                    s_sdma_wptr, s_sdma_rptr_cached);
            ring_mark_failed(&s_sdma_failed, "SDMA0", "ring space timeout");
            return 0;
        }

        if (dt < 2000ull) {
            _mm_pause();
        } else {
            if (g_proc && g_proc->killed) {
                return 0;
            }

            if (!sched_is_idle()) {
                sched_sleep(&s_sdma_wptr, 1);
            } else {
                udelay(100);
            }
        }
    }
}

int sdma0_wait_host_fence_ex(u32 expect, u32 timeout_ms, int ignore_killed, int mark_fail)
{
    volatile u32 *fp = s_host_fence_va;
    _mm_lfence();

    if ((i32)(*fp - expect) >= 0) {
        return 1;
    }

    if (s_sdma_failed || timeout_ms == 0u) {
        if (mark_fail && !s_sdma_failed) {
            ring_mark_failed(&s_sdma_failed, "SDMA0", "fence wait timeout");
        }

        return 0;
    }

    u64 t0 = time_us();
    u64 limit_us = (u64)timeout_ms * 1000ull;
    u64 spin_lim = (limit_us < 1000ull) ? limit_us : 1000ull;
    int held = bkl_held();

    /* Short spin + sub-millisecond poll (up to 1 ms) outside the BKL with interrupts
       enabled so multi-threaded apps and CPU 0 timer ticks are never stalled and
       0.5-1 ms completions avoid an extra 1 ms scheduler tick. */
    if (held) {
        bkl_unlock();
        _enable();
    }

    int done = 0;
    for (;;) {
        _mm_lfence();

        if ((i32)(*fp - expect) >= 0) {
            done = 1;
            break;
        }

        if (s_sdma_failed) {
            break;
        }

        u64 dt = time_us() - t0;
        if (dt >= spin_lim) {
            break;
        }

        if (dt < 100ull) {
            _mm_pause();
        } else if (dt < 500ull) {
            udelay(5);
        } else {
            udelay(50);
        }
    }

    if (held) {
        _disable();
        bkl_lock();
    }

    if (done) {
        return 1;
    }

    if (s_sdma_failed) {
        return 0;
    }

    for (;;) {
        _mm_lfence();

        if ((i32)(*fp - expect) >= 0) {
            return 1;
        }

        if (s_sdma_failed) {
            return 0;
        }

        u64 dt = time_us() - t0;
        if (dt >= limit_us) {
            if (mark_fail) {
                ring_mark_failed(&s_sdma_failed, "SDMA0", "fence wait timeout");
            }

            return 0;
        }

        if (!ignore_killed && g_proc && g_proc->killed) {
            return 0;
        }

        if (!sched_is_idle()) {
            sched_sleep(&s_sdma_fence_seq, 1);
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

int sdma0_wait_host_fence(u32 expect, u32 timeout_ms)
{
    return sdma0_wait_host_fence_ex(expect, timeout_ms, 0, 1);
}

/* Emit a fresh host-RAM fence on SDMA0 (caller holds s_gpu_mtx).
   Returns the new fence seq, or 0 if SDMA0 is unavailable/failed/full. */
u32 sdma0_emit_barrier_fence(void)
{
    if (!s_sdma_ready || s_sdma_failed || !s_host_fence_gva) {
        return 0;
    }

    if (!sdma0_ensure_space(32u)) {
        return 0;
    }

    if (++s_sdma_fence_seq == 0u) {
        s_sdma_fence_seq = 1u;
    }

    u32 seq = s_sdma_fence_seq;
    sdma0_push(SDMA_OP_FENCE | SDMA_FENCE_MTYPE_UC);
    sdma0_push((u32)s_host_fence_gva);
    sdma0_push((u32)(s_host_fence_gva >> 32));
    sdma0_push(seq);
    sdma0_commit();
    return seq;
}

u32 sdma0_submit_copy_host_fence(u64 dst_va, u64 src_va, u64 bytes)
{
    /* SDMA 5.2 COPY_LINEAR count is 22 bits (max 4 MB). Chunk at 2 MB and flush
       intermediate batches if a transfer exceeds 16 MB so the 16 KB ring never fills. */
    const u64 max_chunk = 2ull << 20;
    u64 off = 0;
    u32 batch_chunks = 0;
    u32 seq = 0;
    while (off < bytes) {
        if (batch_chunks == 0) {
            /* 8 chunks * 7 dw + 5 GCR + 4 FENCE + 15 align = 80 dw max per batch. */
            if (!sdma0_ensure_space(80u)) {
                return 0;
            }
        }

        u64 n = bytes - off;
        if (n > max_chunk) {
            n = max_chunk;
        }

        sdma0_push(SDMA_OP_COPY | (SDMA_SUBOP_COPY_LINEAR << 8));
        sdma0_push((u32)(n - 1ull));
        sdma0_push(0u);
        sdma0_push((u32)(src_va + off));
        sdma0_push((u32)((src_va + off) >> 32));
        sdma0_push((u32)(dst_va + off));
        sdma0_push((u32)((dst_va + off) >> 32));
        off += n;
        batch_chunks++;

        if (off == bytes || batch_chunks >= 8u) {
            if (++s_sdma_fence_seq == 0u) {
                s_sdma_fence_seq = 1u;
            }

            seq = s_sdma_fence_seq;
            /* D2H writes to UC GART host RAM; skip GL2/L1/L0 invalidate so GL2 stays hot.
               H2D/D2D writes to VRAM; flush+invalidate GL2/GLM/GL1/GLV/GLK/GLI so compute
               shaders see fresh data and code (Linux sdma_v5_2_ring_emit_mem_sync). */
            int dst_is_gart =
                (s_gart_ready && dst_va >= s_gart_start && dst_va < s_gart_start + s_gart_size);
            u32 gcr = dst_is_gart ? GCR_CNTL_GL2_WB
                                  : (GCR_CNTL_GL2_WB | GCR_CNTL_GL2_INV | GCR_CNTL_GLM_INV |
                                     GCR_CNTL_GL1_INV | GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV |
                                     GCR_CNTL_GLI_INV_ALL);
            sdma0_emit_gcr(gcr);
            sdma0_push(SDMA_OP_FENCE | SDMA_FENCE_MTYPE_UC);
            sdma0_push((u32)s_host_fence_gva);
            sdma0_push((u32)(s_host_fence_gva >> 32));
            sdma0_push(seq);
            sdma0_commit();

            if (off < bytes) {
                if (!sdma0_wait_host_fence(seq, 5000)) {
                    return 0;
                }
            }

            batch_chunks = 0;
        }
    }
    return seq;
}

/* Zero up to 16 MB of VRAM at dst_mc using hardware-verified SDMA_OP_COPY from
 * the permanently-zeroed 512 KB STAGE_ZERO_OFF buffer. Caller holds s_gpu_mtx.
 * Emits GCR + host-RAM fence and returns the fence seq (caller waits unlocked),
 * or 0 on error. */
u32 sdma0_submit_zero_chunk(u64 dst_mc, u64 bytes)
{
    if (!s_sdma_ready || s_sdma_failed || !bytes || !s_host_fence_gva) {
        return 0;
    }

    if (bytes > (16ull << 20)) {
        bytes = 16ull << 20;
    }

    /* Up to 32 chunks * 7 dw + 5 GCR + 4 FENCE + 15 align = 248 dw max. */
    if (!sdma0_ensure_space(260u)) {
        return 0;
    }

    u64 zero_mc = stage_mc_addr(STAGE_ZERO_OFF);
    u64 off = 0;
    while (off < bytes) {
        u64 n = bytes - off;
        if (n > STAGE_ZERO_SIZE) {
            n = STAGE_ZERO_SIZE;
        }

        sdma0_push(SDMA_OP_COPY | (SDMA_SUBOP_COPY_LINEAR << 8));
        sdma0_push((u32)(n - 1ull));
        sdma0_push(0u);
        sdma0_push((u32)zero_mc);
        sdma0_push((u32)(zero_mc >> 32));
        sdma0_push((u32)(dst_mc + off));
        sdma0_push((u32)((dst_mc + off) >> 32));
        off += n;
    }

    if (++s_sdma_fence_seq == 0u) {
        s_sdma_fence_seq = 1u;
    }

    u32 seq = s_sdma_fence_seq;
    sdma0_emit_gcr(GCR_CNTL_GL2_WB | GCR_CNTL_GL2_INV | GCR_CNTL_GLM_INV | GCR_CNTL_GL1_INV |
                   GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV | GCR_CNTL_GLI_INV_ALL);
    sdma0_push(SDMA_OP_FENCE | SDMA_FENCE_MTYPE_UC);
    sdma0_push((u32)s_host_fence_gva);
    sdma0_push((u32)(s_host_fence_gva >> 32));
    sdma0_push(seq);
    sdma0_commit();
    return seq;
}

/* Zero [vpa, vpa + sz) in VRAM via 16 MB SDMA0 batches without holding s_gpu_mtx
 * or BKL across SDMA waits. Returns 1 on success, 0 if SDMA0 is unavailable or timed out. */
int sdma0_zero_vram_unlocked(u64 vpa, u64 sz)
{
    if (!s_sdma_ready || s_sdma_failed) {
        return 0;
    }

    for (u64 off = 0; off < sz;) {
        u64 chunk = sz - off;
        if (chunk > (16ull << 20)) {
            chunk = 16ull << 20;
        }

        kmutex_lock(&s_gpu_mtx);
        u32 seq = sdma0_submit_zero_chunk(s_fb_start + vpa + off, chunk);
        kmutex_unlock(&s_gpu_mtx);

        if (!seq || !sdma0_wait_host_fence_ex(seq, 5000, 1, 0)) {
            static int s_zero_fail_logged;

            if (!s_zero_fail_logged) {
                s_zero_fail_logged = 1;
                kprintf("amdgpu: VRAM zeroing failed at 0x%llx (%llu B); withholding span\n", vpa,
                        sz);
            }

            return 0;
        }

        off += chunk;
    }
    return 1;
}

/* Global live VRAM (BAR0 CPU-visible + high non-visible) and GART allocators,
   shared across all live contexts so multiple contexts cannot collide. */
AmdVramAlloc *s_live_vram_vis;
AmdVramAlloc *s_live_vram_hi;
AmdVramAlloc *s_live_gart;
int s_vram_reclaim_busy;

#define MAX_WITHHELD_VRAM 64
static struct {
    int used, visible;
    u64 pa, sz;
} s_withheld_vram[MAX_WITHHELD_VRAM];
static int s_withheld_count;

static void amdgpu_live_allocators_free(void)
{
    if (s_live_vram_vis) {
        pages_free(s_live_vram_vis, GPU_ALLOC_PAGES);
        s_live_vram_vis = NULL;
    }

    if (s_live_vram_hi) {
        pages_free(s_live_vram_hi, GPU_ALLOC_PAGES);
        s_live_vram_hi = NULL;
    }

    if (s_live_gart) {
        pages_free(s_live_gart, GPU_ALLOC_PAGES);
        s_live_gart = NULL;
    }
}

int amdgpu_live_allocators_init(void)
{
    if (s_live_vram_vis && s_live_vram_hi && s_live_gart) {
        return 1;
    }

    if (!s_live_vram_vis) {
        s_live_vram_vis = (AmdVramAlloc *)pages_alloc(GPU_ALLOC_PAGES, 1);
    }

    if (!s_live_vram_hi) {
        s_live_vram_hi = (AmdVramAlloc *)pages_alloc(GPU_ALLOC_PAGES, 1);
    }

    if (!s_live_gart) {
        s_live_gart = (AmdVramAlloc *)pages_alloc(GPU_ALLOC_PAGES, 1);
    }

    if (!s_live_vram_vis || !s_live_vram_hi || !s_live_gart) {
        amdgpu_live_allocators_free();
        return 0;
    }

    u64 vtot = s_vram_total_bytes;
    /* Reserve top 16 MB for IP Discovery/VBIOS TMR, plus 64 MB on Phoenix for the
     * high-VRAM PSP 13.0.4 TMR (kept reserved across kexec warm reloads too). */
    u64 top_rsv = LIVE_VRAM_TOP_RSV;

    if (s_hw_info.is_phoenix) {
        u64 phx_tmr = s_psp_tmr_size > (64ull << 20) ? s_psp_tmr_size : (64ull << 20);
        top_rsv += phx_tmr;
    }

    u64 vmax = (vtot > top_rsv) ? ((vtot - top_rsv) & ~0xFFFFFull) : 0;
    if (s_psp_tmr_size && s_psp_tmr_vram_off >= LIVE_VRAM_MIN_OFF && s_psp_tmr_vram_off < vmax) {
        vmax = s_psp_tmr_vram_off;
    }

    u64 vis_end = s_hw_info.vram_size;
    if (vis_end > vmax) {
        vis_end = vmax;
    }

    u64 vis_sz = (vis_end > LIVE_VRAM_MIN_OFF) ? (vis_end - LIVE_VRAM_MIN_OFF) : 0;
    u64 hi_base = (vis_end > LIVE_VRAM_MIN_OFF) ? vis_end : LIVE_VRAM_MIN_OFF;
    u64 hi_sz = (vmax > hi_base) ? (vmax - hi_base) : 0;

    vram_init(s_live_vram_vis, LIVE_VRAM_MIN_OFF, vis_sz);
    vram_init(s_live_vram_hi, hi_base, hi_sz);
    vram_init(s_live_gart, LIVE_GART_USER_LO,
              (s_gart_size > LIVE_GART_USER_LO + GPU_PAGE_SIZE)
                  ? (s_gart_size - LIVE_GART_USER_LO - GPU_PAGE_SIZE)
                  : 0);
    return 1;
}

int amdgpu_live_ensure(int need_gfx)
{
    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) {
        return 0;
    }

    if (s_hw_info.is_phoenix) {
        /* Phoenix: PSP + SMU EnableGfxImu powers up GFXHUB before GART setup. */
        if (!s_psp_booted && !amdgpu_pspboot_locked()) {
            return 0;
        }

        if (!amdgpu_setup_gart()) {
            return 0;
        }
    } else {
        /* Navi 21: program GFXHUB GART & VM apertures BEFORE PSP RLC autoload. */
        if (!amdgpu_setup_gart()) {
            return 0;
        }

        if (!s_psp_booted && !amdgpu_pspboot_locked()) {
            return 0;
        }
    }

    /* Shared GC golden regs, GRBM CAM (GC 10.3), SH_MEM, GDS clear run ONCE before MEC0/GFX0. */
    if (!amdgpu_gc_common_init()) {
        return 0;
    }

    if (!amdgpu_sdma0_init() || !amdgpu_mec0_init()) {
        return 0;
    }

    if (need_gfx && !amdgpu_gfx0_init()) {
        return 0;
    }

    return amdgpu_live_allocators_init();
}

void gpu_withhold_vram_locked(int visible, u64 pa, u64 sz)
{
    for (int i = 0; i < MAX_WITHHELD_VRAM; i++) {
        if (!s_withheld_vram[i].used) {
            s_withheld_vram[i].used = 1;
            s_withheld_vram[i].visible = visible;
            s_withheld_vram[i].pa = pa;
            s_withheld_vram[i].sz = sz;
            s_withheld_count++;
            return;
        }
    }
    s_withheld_count++;
    static int s_wh_full_logged;

    if (!s_wh_full_logged) {
        s_wh_full_logged = 1;
        kprintf(
            "amdgpu: withheld VRAM table full (MAX_WITHHELD_VRAM=%d); leaking 0x%llx (%llu B)\n",
            MAX_WITHHELD_VRAM, pa, sz);
    }
}

void gpu_maybe_free_allocators_locked(void)
{
    if (!amdgpu_has_active_ctx() && !amdgpu_has_quarantined_vmid() && s_vram_reclaim_busy == 0 &&
        s_withheld_count == 0 && !amdgpu_disp_is_active() && !amdgpu_disp_wallpaper_mc()) {
        amdgpu_live_allocators_free();
    }
}

void gpu_retry_withheld_vram(void)
{
    if (!s_withheld_count || !s_sdma_ready || s_sdma_failed) {
        return;
    }

    if (!amdgpu_disp_wait_comp(0)) {
        return;
    }

    if (s_mec_ready && s_mec_fence_seq && !mec0_wait_fence_ex(s_mec_fence_seq, 0, 1, 0)) {
        return;
    }

    if (s_gfx_ready && s_gfx_fence_seq && !gfx0_wait_fence_ex(s_gfx_fence_seq, 0, 1, 0)) {
        return;
    }

    for (int i = 0; i < MAX_WITHHELD_VRAM; i++) {
        kmutex_lock(&s_gpu_mtx);

        if (!s_withheld_vram[i].used) {
            kmutex_unlock(&s_gpu_mtx);
            continue;
        }

        int vis = s_withheld_vram[i].visible;
        u64 pa = s_withheld_vram[i].pa, sz = s_withheld_vram[i].sz;
        s_withheld_vram[i].used = 0;
        s_withheld_count--;
        s_vram_reclaim_busy++;
        kmutex_unlock(&s_gpu_mtx);

        int ok = sdma0_zero_vram_unlocked(pa, sz);

        kmutex_lock(&s_gpu_mtx);

        if (ok) {
            AmdVramAlloc *al = vis ? s_live_vram_vis : s_live_vram_hi;
            if (al) {
                vram_free(al, pa, sz);
            }
        } else {
            gpu_withhold_vram_locked(vis, pa, sz);
        }

        s_vram_reclaim_busy--;
        kmutex_unlock(&s_gpu_mtx);

        if (!ok) {
            break;
        }
    }
}

static void nbio77_set_sdma_doorbell_range(u32 db_idx, u32 db_size)
{
    /* Linux nbio_v7_7_sdma_doorbell_range + amdgpu_device_pcie_port_wreg:
     * indirect RSMU index/data on HWID_NBIF base[1], targeting base[3] + 0x4F0AFB.
     * Caller holds s_gpu_mtx. */
    u32 reg = 0, idx_reg = 0, dat_reg = 0;
    if (!ip_reg(HWID_NBIF, 0, 3, NBIO77_CSDMA_DB_RANGE, &reg) ||
        !ip_reg(HWID_NBIF, 0, 1, NBIO77_RSMU_INDEX, &idx_reg) ||
        !ip_reg(HWID_NBIF, 0, 1, NBIO77_RSMU_DATA, &dat_reg)) {
        kprintf("amdgpu: NBIO 7.7 CSDMA doorbell range bases missing in IP Discovery\n");
        return;
    }

    mmio_w32(idx_reg, reg * 4u);
    (void)mmio_r32(idx_reg);
    u32 cur = mmio_r32(dat_reg);
    cur = (cur & ~(0x00000FFCu | 0x00FF0000u)) | ((db_idx << 2) & 0x00000FFCu) |
          ((db_size << 16) & 0x00FF0000u);
    mmio_w32(idx_reg, reg * 4u);
    (void)mmio_r32(idx_reg);
    mmio_w32(dat_reg, cur);
    (void)mmio_r32(dat_reg);
}

int amdgpu_sdma0_init(void)
{
    if (s_gpu_quiesced || s_sdma_failed) {
        return 0;
    }

    if (s_sdma_ready) {
        return 1;
    }

    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) {
        return 0;
    }

    /* 1. Halt SDMA0, stop RB/IB, pulse GRBM soft reset for SDMA0. */
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_CNTL, ip_r32(HWID_GC, 0, SDMA0_GFX_RB_CNTL) & ~SDMA0_RB_ENABLE);
    ip_w32(HWID_GC, 0, SDMA0_GFX_IB_CNTL, ip_r32(HWID_GC, 0, SDMA0_GFX_IB_CNTL) & ~SDMA0_IB_ENABLE);
    ip_w32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl,
           ip_r32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl) | SDMA0_F32_HALT);

    if (!s_regs.is_gfx11) {
        u32 sr = ip_r32(HWID_GC, 0, GC_GRBM_SOFT_RESET);
        ip_w32(HWID_GC, 0, GC_GRBM_SOFT_RESET, sr | GRBM_SOFT_RESET_SDMA0);
        (void)ip_r32(HWID_GC, 0, GC_GRBM_SOFT_RESET);
        udelay(50);
        ip_w32(HWID_GC, 0, GC_GRBM_SOFT_RESET, sr & ~GRBM_SOFT_RESET_SDMA0);
        (void)ip_r32(HWID_GC, 0, GC_GRBM_SOFT_RESET);
        udelay(50);
    }

    /* 2. Zero 16 KB ring & 4 KB WB page in BAR0-visible VRAM. */
    stage_zero_vram(STAGE_SDMA_RING_OFF, 16384);
    stage_zero_vram(STAGE_SDMA_WB_OFF, 4096);
    amdgpu_hdp_flush();
    s_sdma_wptr = 0;
    s_sdma_committed = 0;
    s_sdma_rptr_cached = 0;
    s_sdma_fence_seq = 0;

    if (s_host_fence_va) {
        *s_host_fence_va = 0u;
    }

    /* 3. Unhalt F32 & enable auto ctxsw (matching sdma_v5_2_start / sdma_v6_0_start). */
    ip_w32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl,
           ip_r32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl) & ~SDMA0_F32_HALT);
    ip_w32(HWID_GC, 0, SDMA0_CNTL,
           ip_r32(HWID_GC, 0, SDMA0_CNTL) | SDMA0_CNTL__AUTO_CTXSW_ENABLE_MASK);

    /* 4. Configure SDMA0 GFX ring (sdma_v5_2_gfx_resume / sdma_v6_0_gfx_resume). */
    if (!s_regs.is_gfx11) {
        ip_w32(HWID_GC, 0, SDMA0_SEM_WAIT_TIMER_CNTL, 0u);
    }

    u32 rb_cntl = ip_r32(HWID_GC, 0, SDMA0_GFX_RB_CNTL);
    rb_cntl = (rb_cntl & ~(SDMA0_RB_ENABLE | SDMA0_GFX_RB_CNTL__RB_SIZE_MASK)) |
              (12u << SDMA0_GFX_RB_CNTL__RB_SIZE__SHIFT); /* 2^12 = 4096 dwords = 16 KB */

    if (s_regs.is_gfx11) {
        rb_cntl |= SDMA6_RB_PRIV;
    }

    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_CNTL, rb_cntl);

    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_RPTR, 0u);
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_RPTR_HI, 0u);
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_WPTR, 0u);
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_WPTR_HI, 0u);

    u64 rptr_mc = stage_mc_addr(STAGE_SDMA_WB_OFF + 0x00);
    u64 wptr_mc = stage_mc_addr(STAGE_SDMA_WB_OFF + 0x40);
    u64 ring_mc = stage_mc_addr(STAGE_SDMA_RING_OFF);

    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_WPTR_POLL_LO, (u32)wptr_mc);
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_WPTR_POLL_HI, (u32)(wptr_mc >> 32));

    if (!s_regs.is_gfx11) {
        u32 poll_cntl = ip_r32(HWID_GC, 0, SDMA0_GFX_RB_WPTR_POLL_CNTL);
        ip_w32(HWID_GC, 0, SDMA0_GFX_RB_WPTR_POLL_CNTL,
               poll_cntl | SDMA0_GFX_RB_WPTR_POLL_CNTL__F32_POLL_ENABLE_MASK);
    }

    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_RPTR_ADDR_HI, (u32)(rptr_mc >> 32));
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_RPTR_ADDR_LO, (u32)rptr_mc & ~3u);

    rb_cntl |= SDMA0_GFX_RB_CNTL__RPTR_WRITEBACK_ENABLE_MASK; /* RPTR_WRITEBACK_ENABLE = 1 */

    if (s_regs.is_gfx11) {
        rb_cntl |= SDMA6_RB_F32_WPTR_POLL_EN;
    }

    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_BASE, (u32)(ring_mc >> 8));
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_BASE_HI, (u32)(ring_mc >> 40));

    ip_w32(HWID_GC, 0, SDMA0_GFX_MINOR_PTR_UPDATE, 1u);
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_WPTR, 0u);
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_WPTR_HI, 0u);

    u32 db = ip_r32(HWID_GC, 0, SDMA0_GFX_DOORBELL) | SDMA0_DB_ENABLE;
    u32 dbo =
        (ip_r32(HWID_GC, 0, SDMA0_GFX_DOORBELL_OFFSET) & ~0x0FFFFFFCu) | (AMD_DB_SDMA0_IDX << 2);
    ip_w32(HWID_GC, 0, SDMA0_GFX_DOORBELL, db);
    ip_w32(HWID_GC, 0, SDMA0_GFX_DOORBELL_OFFSET, dbo);

    if (s_regs.is_gfx11) {
        nbio77_set_sdma_doorbell_range(AMD_DB_SDMA0_IDX, AMD_DB_SDMA_RANGE_SIZE);
    } else {
        u32 nbio_db = (AMD_DB_SDMA0_IDX << 2) |
                      (AMD_DB_SDMA_RANGE_SIZE << BIF_SDMA0_DOORBELL_RANGE__SIZE__SHIFT);
        ip_w32(HWID_NBIF, 2, NBIO_SDMA0_DOORBELL_RANGE, nbio_db);
    }

    ip_w32(HWID_GC, 0, SDMA0_GFX_MINOR_PTR_UPDATE, 0u);

    if (!s_regs.is_gfx11) {
        u32 cntl = ip_r32(HWID_GC, 0, SDMA0_CNTL) | SDMA0_CNTL__UTC_L1_ENABLE_MASK |
                   SDMA0_CNTL__MIDCMD_PREEMPT_ENABLE_MASK;
        ip_w32(HWID_GC, 0, SDMA0_CNTL, cntl);
    }

    u32 utcl1 = ip_r32(HWID_GC, 0, SDMA0_UTCL1_CNTL);
    utcl1 = (utcl1 & ~((7u << 9) | (0x1Fu << 1))) | (3u << 9) | (9u << 1);
    ip_w32(HWID_GC, 0, SDMA0_UTCL1_CNTL, utcl1);

    u32 upage = (ip_r32(HWID_GC, 0, s_regs.sdma0_utcl1_page) & 0xFF0FFFu) |
                SDMA0_UTCL1_PAGE__LLC_NOALLOC_MASK;
    ip_w32(HWID_GC, 0, s_regs.sdma0_utcl1_page, upage);

    ip_w32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl,
           ip_r32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl) & ~SDMA0_F32_HALT);
    ip_w32(HWID_GC, 0, SDMA0_GFX_RB_CNTL, rb_cntl | SDMA0_RB_ENABLE);
    ip_w32(HWID_GC, 0, SDMA0_GFX_IB_CNTL, ip_r32(HWID_GC, 0, SDMA0_GFX_IB_CNTL) | SDMA0_IB_ENABLE);

    s_sdma_ready = 1;
    return 1;
}

#if AMDGPU_DIAG
int sdma0_wait_u32(volatile u32 *ptr, u32 expect, u32 timeout_ms)
{
    u64 t0 = time_us();
    u64 limit_us = (u64)timeout_ms * 1000ull;
    for (;;) {
        amdgpu_hdp_invalidate();

        if (*ptr == expect) {
            return 1;
        }

        u64 dt = time_us() - t0;
        if (dt >= limit_us) {
            return 0;
        }

        if (dt < 2000ull) {
            udelay(10);
        } else {
            if (g_proc && g_proc->killed) {
                return 0;
            }

            if (!sched_is_idle()) {
                sched_sleep(&s_sdma_fence_seq, 1);
            } else {
                udelay(100);
            }
        }
    }
}

static void sdma0_dump_fault(const char *tag)
{
    kprintf("    [%s] RPTR=0x%08x WPTR=0x%08x STAT=0x%08x F32=0x%08x DB=0x%08x\n", tag,
            ip_r32(HWID_GC, 0, SDMA0_GFX_RB_RPTR), ip_r32(HWID_GC, 0, SDMA0_GFX_RB_WPTR),
            ip_r32(HWID_GC, 0, SDMA0_STATUS_REG),
            ip_r32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl),
            ip_r32(HWID_GC, 0, SDMA0_GFX_DOORBELL));
    kprintf("    [%s] GCVM_FAULT=0x%08x ADDR=0x%08x_%08x UTCL1_RD=0x%08x WR=0x%08x\n", tag,
            ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS), ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_ADDR_HI32),
            ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_ADDR_LO32),
            ip_r32(HWID_GC, 0, s_regs.sdma0_utcl1_rd_stat),
            ip_r32(HWID_GC, 0, s_regs.sdma0_utcl1_wr_stat));
}

void amdgpu_cmd_dmatest(void)
{
    if (gpu_active_ctx_count() > 0) {
        kprintf("  dmatest: refused while a Ring-3 GPU context is active\n");
        return;
    }

    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) {
        kprintf("  dmatest: no live AMD GPU BAR5/BAR0/BAR2 available\n");
        return;
    }

    /* Ensure SDMA0 ucode is loaded via PSP if not already present. */
    if (!s_psp_booted && ip_r32(HWID_GC, 0, SDMA0_UCODE_CHECKSUM) == 0) {
        kprintf("  dmatest: SDMA0_UCODE_CHECKSUM=0 -> running pspboot first...\n");

        if (!amdgpu_cmd_pspboot()) {
            kprintf("  dmatest: aborted (pspboot failed)\n");
            return;
        }
    }

    kmutex_lock(&s_gpu_mtx);
    int init_ok = amdgpu_setup_gart() && amdgpu_sdma0_init();
    kmutex_unlock(&s_gpu_mtx);

    if (!init_ok) {
        kprintf("  dmatest: failed to initialize GCVM GART or SDMA0 ring\n");
        return;
    }

    u64 free0 = mm_free_pages();

    kprintf("  SDMA 5.2 live hardware DMA test (GART=0x%llx, DB_IDX=0x%x, UCODE_CRC=0x%08x):\n",
            s_gart_start, AMD_DB_SDMA0_IDX, ip_r32(HWID_GC, 0, SDMA0_UCODE_CHECKSUM));

    /* Test 1: SDMA_OP_WRITE linear 0xDEADBEEF via BAR2 64-bit doorbell. */
    volatile u32 *test_wb = (volatile u32 *)(s_stage_cpu + STAGE_SDMA_WB_OFF + 0x80);
    volatile u32 *fence_wb = (volatile u32 *)(s_stage_cpu + STAGE_SDMA_WB_OFF + 0xC0);
    *test_wb = 0xCAFEDEADu;
    amdgpu_hdp_flush();

    u64 test_mc = stage_mc_addr(STAGE_SDMA_WB_OFF + 0x80);
    u64 t0 = time_us();
    kmutex_lock(&s_gpu_mtx);

    int sp1 = sdma0_ensure_space(16u);
    if (sp1) {
        sdma0_push(SDMA_OP_WRITE | (SDMA_SUBOP_WRITE_LINEAR << 8));
        sdma0_push((u32)test_mc);
        sdma0_push((u32)(test_mc >> 32));
        sdma0_push(0u);
        sdma0_push(0xDEADBEEFu);
        sdma0_commit();
    }

    kmutex_unlock(&s_gpu_mtx);

    if (!sp1) {
        kprintf("    [1/4] SDMA0 WRITE_LINEAR: FAIL (ring full)\n");
        return;
    }

    if (!sdma0_wait_u32(test_wb, 0xDEADBEEFu, 500)) {
        kprintf("    [1/4] SDMA0 WRITE_LINEAR: FAIL (got 0x%08x, exp 0xDEADBEEF)\n", *test_wb);
        sdma0_dump_fault("WRITE");
        return;
    }

    kprintf("    [1/4] SDMA0 WRITE_LINEAR (BAR2 doorbell): PASS (%llu us)\n", time_us() - t0);

    /* Test 2: 2 MB VRAM -> VRAM SDMA_OP_COPY_LINEAR + SDMA_OP_FENCE. */
    const u32 copy_bytes = 2u << 20;
    const u32 copy_dwords = copy_bytes / 4u;
    volatile u32 *vsrc = (volatile u32 *)(s_stage_cpu + STAGE_SDMA_VSRC_OFF);
    volatile u32 *vdst = (volatile u32 *)(s_stage_cpu + STAGE_SDMA_VDST_OFF);
    for (u32 i = 0; i < copy_dwords; i++) {
        vsrc[i] = 0xA5000000u ^ (i * 0x00010001u);
        vdst[i] = 0u;
    }
    amdgpu_hdp_flush();

    u64 vsrc_mc = stage_mc_addr(STAGE_SDMA_VSRC_OFF);
    u64 vdst_mc = stage_mc_addr(STAGE_SDMA_VDST_OFF);
    u64 fence_mc = stage_mc_addr(STAGE_SDMA_WB_OFF + 0xC0);

    t0 = time_us();
    u32 seq1 = 0;
    kmutex_lock(&s_gpu_mtx);

    int sp2 = sdma0_ensure_space(24u);
    if (sp2) {
        if (++s_sdma_fence_seq == 0u) {
            s_sdma_fence_seq = 1u;
        }

        seq1 = s_sdma_fence_seq;
        sdma0_push(SDMA_OP_COPY | (SDMA_SUBOP_COPY_LINEAR << 8));
        sdma0_push(copy_bytes - 1u);
        sdma0_push(0u);
        sdma0_push((u32)vsrc_mc);
        sdma0_push((u32)(vsrc_mc >> 32));
        sdma0_push((u32)vdst_mc);
        sdma0_push((u32)(vdst_mc >> 32));
        sdma0_push(SDMA_OP_FENCE | SDMA_FENCE_MTYPE_UC);
        sdma0_push((u32)fence_mc);
        sdma0_push((u32)(fence_mc >> 32));
        sdma0_push(seq1);
        sdma0_commit();
    }

    kmutex_unlock(&s_gpu_mtx);

    if (!sp2) {
        kprintf("    [2/4] VRAM->VRAM 2 MB copy: FAIL (ring full)\n");
        return;
    }

    if (!sdma0_wait_u32(fence_wb, seq1, 500)) {
        kprintf("    [2/4] VRAM->VRAM 2 MB copy: FAIL (fence=%u exp=%u)\n", *fence_wb, seq1);
        sdma0_dump_fault("V2V");
        return;
    }

    u64 dt_v2v = time_us() - t0;
    if (!dt_v2v) {
        dt_v2v = 1;
    }

    amdgpu_hdp_invalidate();
    u32 vbad = 0;
    for (u32 i = 0; i < copy_dwords; i++) {
        if (vdst[i] != (0xA5000000u ^ (i * 0x00010001u))) {
            vbad++;
        }
    }
    u64 v_mbs = ((u64)copy_bytes * 1000000ull) / (dt_v2v * (1024ull * 1024ull));
    kprintf("    [2/4] VRAM->VRAM 2 MB copy: %s (bad=%u, %llu us, %llu MB/s)\n",
            vbad == 0 ? "PASS" : "FAIL", vbad, dt_v2v, v_mbs);

    /* Tests 3 & 4: Separate Host->VRAM (H2D) and VRAM->Host (D2H) 2 MB PCIe DMA via GCVM GART! */
    u64 np = (copy_bytes * 2u) / PAGE_SIZE;
    u64 host_pa = 0;

    u32 *host_va = (u32 *)dma_alloc(np, 1, DMA_HIGH | DMA_ZERO, &host_pa);
    if (!host_va) {
        kprintf("    [3/4] Host<->VRAM: OOM allocating 4 MB DMA buffer\n");
        return;
    }

    u32 *hsrc = host_va;
    u32 *hdst = host_va + copy_dwords;
    for (u32 i = 0; i < copy_dwords; i++) {
        hsrc[i] = 0x5A120000u ^ (i * 0x01010003u);
        hdst[i] = 0u;
    }
    _mm_sfence();

    /* Map 4 MB contiguous host DMA buffer into GCVM_CONTEXT0 GART @ gart_start. */
    kmutex_lock(&s_gpu_mtx);
    int map_ok = amdgpu_gart_map_host(0, host_pa, np);
    u64 hsrc_gva = s_gart_start;
    u64 hdst_gva = s_gart_start + copy_bytes;

    /* Test 3: Host -> VRAM (H2D) 2 MB + GCR + Host-RAM Fence + Verify VRAM contents. */
    stage_zero_vram(STAGE_SDMA_VDST_OFF, copy_bytes);
    amdgpu_hdp_flush();

    t0 = time_us();
    u32 seq2 = map_ok ? sdma0_submit_copy_host_fence(vdst_mc, hsrc_gva, copy_bytes) : 0u;
    kmutex_unlock(&s_gpu_mtx);

    if (!map_ok || !seq2 || !sdma0_wait_host_fence(seq2, 1000)) {
        kprintf("    [3/4] Host->VRAM 2 MB PCIe DMA: FAIL (fence=%u exp=%u)\n", *s_host_fence_va,
                seq2);
        sdma0_dump_fault("H2D");

        if (seq2) {
            /* Timeout while SDMA copy may still be in flight: retain buffer and GART mapping. */
            kprintf(
                "    [3/4] Retaining 4 MB DMA buffer to prevent late SDMA access to reused RAM\n");
        } else {
            kmutex_lock(&s_gpu_mtx);

            int unmap_ok = amdgpu_gart_unmap(0, np);
            if (!unmap_ok) {
                gpu_mark_all_rings_failed("dmatest H2D GART unmap TLB flush timeout");
            }

            kmutex_unlock(&s_gpu_mtx);

            if (unmap_ok) {
                dma_free(host_va, np);
            }
        }

        return;
    }

    u64 dt_h2d = time_us() - t0;
    if (!dt_h2d) {
        dt_h2d = 1;
    }

    amdgpu_hdp_invalidate();
    u32 h2d_bad = 0, h2d_first = 0, h2d_got = 0;
    for (u32 i = 0; i < copy_dwords; i++) {
        u32 v = vdst[i];
        if (v != hsrc[i]) {
            if (!h2d_bad) {
                h2d_first = i;
                h2d_got = v;
            }

            h2d_bad++;
        }
    }
    u64 h2d_mbs = ((u64)copy_bytes * 1000000ull) / (dt_h2d * (1024ull * 1024ull));
    kprintf("    [3/4] Host->VRAM 2 MB PCIe DMA: %s (bad=%u, %llu us, %llu MB/s, pa=0x%llx)\n",
            h2d_bad == 0 ? "PASS" : "FAIL", h2d_bad, dt_h2d, h2d_mbs, host_pa);

    if (h2d_bad) {
        kprintf("          first bad @ dw %u: got=0x%08x exp=0x%08x L2C4=0x%08x FAULT=0x%08x\n",
                h2d_first, h2d_got, hsrc[h2d_first], ip_r32(HWID_GC, 0, GC_VM_L2_CNTL4),
                ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS));
    }

    /* Test 4: VRAM -> Host (D2H) 2 MB + GCR + Host-RAM Fence (strict PCIe ordering!). */
    t0 = time_us();
    kmutex_lock(&s_gpu_mtx);
    u32 seq3 = sdma0_submit_copy_host_fence(hdst_gva, vdst_mc, copy_bytes);
    kmutex_unlock(&s_gpu_mtx);

    if (!seq3 || !sdma0_wait_host_fence(seq3, 1000)) {
        kprintf("    [4/4] VRAM->Host 2 MB PCIe DMA: FAIL (fence=%u exp=%u)\n", *s_host_fence_va,
                seq3);
        sdma0_dump_fault("D2H");

        if (seq3) {
            /* Timeout while SDMA D2H copy may still write into hdst: retain buffer. */
            kprintf("    [4/4] Retaining 4 MB DMA buffer to prevent late SDMA overwrite of reused "
                    "RAM\n");
        } else {
            kmutex_lock(&s_gpu_mtx);

            int unmap_ok = amdgpu_gart_unmap(0, np);
            if (!unmap_ok) {
                gpu_mark_all_rings_failed("dmatest D2H GART unmap TLB flush timeout");
            }

            kmutex_unlock(&s_gpu_mtx);

            if (unmap_ok) {
                dma_free(host_va, np);
            }
        }

        return;
    }

    u64 dt_d2h = time_us() - t0;
    if (!dt_d2h) {
        dt_d2h = 1;
    }

    _mm_lfence();
    u32 d2h_bad = 0, d2h_first = 0, d2h_got = 0;
    for (u32 i = 0; i < copy_dwords; i++) {
        u32 v = hdst[i];
        if (v != hsrc[i]) {
            if (!d2h_bad) {
                d2h_first = i;
                d2h_got = v;
            }

            d2h_bad++;
        }
    }
    u64 d2h_mbs = ((u64)copy_bytes * 1000000ull) / (dt_d2h * (1024ull * 1024ull));
    kmutex_lock(&s_gpu_mtx);

    int unmap_ok = amdgpu_gart_unmap(0, np);
    if (!unmap_ok) {
        gpu_mark_all_rings_failed("dmatest GART unmap TLB flush timeout");
    }

    kmutex_unlock(&s_gpu_mtx);

    if (unmap_ok) {
        dma_free(host_va, np);
    } else {
        kprintf("    [4/4] GART TLB flush timed out; retaining 4 MB DMA buffer\n");
    }

    kprintf("    [4/4] VRAM->Host 2 MB PCIe DMA: %s (bad=%u, %llu us, %llu MB/s, leaked=%lld)\n",
            d2h_bad == 0 ? "PASS" : "FAIL", d2h_bad, dt_d2h, d2h_mbs,
            (i64)(free0 - mm_free_pages()));

    if (d2h_bad) {
        kprintf("          first bad @ dw %u: got=0x%08x exp=0x%08x FAULT=0x%08x\n", d2h_first,
                d2h_got, hsrc[d2h_first], ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS));
    }
}
#endif

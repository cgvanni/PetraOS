/* amdgpu_int.h -- shared by the files amdgpu*.c.
 */
/* AMD RX 6900 XT (Navi 21 / Sienna Cichlid / RDNA 2 / GFX10.3)
 * GPU compute foundation and bare-metal hardware pre-flight diagnostics.
 *
 * Strictly read-only on hardware discovery (no GPU MMIO writes during boot)
 * so bare-metal UEFI GOP desktop bring-up is 100% risk-free.
 */
#pragma once
#include "amdgpu.h"
#include "file32.h"
#include "pe.h"

typedef struct AmdFwImage {
    int loaded;
    const char *name;
    void *va;
    u64 pa;
    u64 npages;
    u64 file_size;
    AmdCommonFwHdr hdr;
    u32 calc_crc;
} AmdFwImage;

/* GPU bring-up workspace (32 MB BAR0-visible VRAM at 64 MB..96 MB) */
#define VRAM_STAGE_OFF            (64ull << 20)
#define STAGE_SDMA_VSRC_OFF       0x01200000ull /* 2 MB VRAM test src buffer        */
#define STAGE_SDMA_VDST_OFF       0x01400000ull /* 2 MB VRAM test dst buffer        */
#define STAGE_MEC_RING_OFF        0x01F00000ull /* 256 KB MEC0 compute ring (64K dw)*/
#define STAGE_MEC_RING_DW         65536u
#define STAGE_MEC_RING_MASK       (STAGE_MEC_RING_DW - 1u)
#define STAGE_MEC_WB_OFF          0x01612000ull /* 4 KB MEC0 rptr/wptr/test/fence   */
#define STAGE_MEC_NOP_IB_OFF      (STAGE_MEC_WB_OFF + 0x100ull) /* 32 B VMID0 NOP IB    */
#define STAGE_COMP_CODE_OFF       0x01670000ull /* 16 KB GPU desktop comp shaders   */
#define STAGE_COMP_LUT_OFF        0x01674000ull /* 32 KB GPU desktop comp LUTs      */
#define STAGE_COMP_IB0_OFF        0x01F40000ull /* 256 KB (64K dw) comp VMID0 IB 0  */
#define STAGE_COMP_IB1_OFF        0x01F80000ull /* 256 KB (64K dw) comp VMID0 IB 1  */
#define STAGE_COMP_IB_DW          65536u
#define STAGE_CAP_IB_OFF          0x01FC0000ull /* 4 KB (1K dw) capture VMID0 IB    */
#define STAGE_CAP_IB_DW           1024u
#define STAGE_ZERO_OFF            0x01680000ull /* 512 KB permanently zeroed VRAM   */
#define STAGE_ZERO_SIZE           (512ull << 10)
#define LIVE_VRAM_MIN_OFF         (128ull << 20) /* 0..64M GOP, 64..96M kernel stage */
#define LIVE_VRAM_TOP_RSV         (16ull << 20)  /* top 16M IP Discovery / VBIOS TMR */
#define LIVE_GART_USER_LO         (32ull << 20)  /* 0..8M dmatest, 8..32M WM backbuf */
#define GPU_ALLOC_PAGES           ((sizeof(AmdVramAlloc) + PAGE_SIZE - 1) / PAGE_SIZE)
#define SMU_MSG_SET_SOFT_MIN_FREQ 0x19u
#define SMU_PPCLK_GFXCLK          0u

/* ------------------------------------------- Ring-3 petragpu.dll syscalls
 *
 * SECURITY MODEL (dual model):
 *   1. Exclusive single-process VMID 0 (PetraGpuCreateContext): shaders access
 *      GPU-mapped VRAM and GART host memory directly (kernel-equivalent GPU
 *      access). Restricted to trusted boot-ramdisk (X:) executables unless
 *      locally overridden via the kernel shell command "gpu vmid0 allow"
 *      (s_vmid0_allow_all). Denied if any other process owns an active context
 *      (VMID 0 or VMID 1..7) or if any VMID is quarantined pending teardown
 *      drain; enforced via s_gpu_owner_proc, s_ctxs[], and s_vmid_quarantine[].
 *      Shader PRIV (bit 20) and DEBUG_MODE (bit 22) bits are stripped from
 *      COMPUTE_PGM_RSRC1 on submission.
 *   2. Up to 7 isolated 4-level GPUVM contexts on VMID 1..7
 *      (PetraGpuCreateVmContext): per-context page tables restrict GPU access
 *      to owned VRAM and pinned host pages (capped per process at 4 contexts /
 *      4 VMIDs and 2048 GPU DMA pins out of 8192 global). Multiple processes may run concurrently
 *      on VMID 1..7; mutually exclusive with another process's VMID 0 context
 *      or a quarantined VMID 0.
 */

#define MAX_GPU_CTXS             8
#define MAX_CTX_PINS             2048
#define MAX_CTX_VRAM             2048
#define MAX_CTX_IBS              32
#define MAX_CTX_VMAPS            256
#define MAX_CTX_VMMAPS           2048
#define GPU_CTX_SCRATCH_IBS      4
#define GPU_CTX_SCRATCH_IB_PAGES 128ull /* 512 KB per kernel scratch IB (fits 2048 dispatches) */

typedef struct GpuCtxPin {
    int used;
    u8 draining; /* 1 while UnpinHost is draining SDMA0        */
    int pin_id;
    u64 gpu_va;
    u64 gart_off;
    u64 user_va;
    u64 npages;
} GpuCtxPin;

typedef struct GpuCtxVram {
    int used;
    int visible;  /* 1 = allocated from s_live_vram_vis, 0 = hi */
    u8 presented; /* 1 once passed to PetraGpuPresentWindow     */
    u64 gpu_va;
    u64 vram_pa; /* byte offset from VRAM 0 (0..vram_size)     */
    u64 size;
} GpuCtxVram;

typedef struct GpuCtxVmap {
    int used;
    u64 vram_off;
    u64 user_va;
    u64 npages;
} GpuCtxVmap;

typedef struct GpuCtxVmMap {
    int used;
    int is_user; /* 1 = pinned host RAM, 0 = VRAM              */
    int pin_id;
    u64 gpu_va;
    u64 vram_pa; /* VRAM byte offset (valid when !is_user)     */
    u64 npages;
    u64 vm_flags; /* PETRAGPU_VM_* flags                        */
} GpuCtxVmMap;

typedef struct GpuCtxIb {
    int used;
    u8 draining; /* 1 while DestroyIB is draining MEC0         */
    u32 *cpu;
    u64 pa;
    u64 npages;
    u64 gpu_va;
    u64 gart_off;
    u32 dw_count;
    u64 last_fence; /* last MEC0 seq emitted for this IB (0=unfenced) */
} GpuCtxIb;

typedef struct AmdVmFault {
    int valid;
    u64 fault_addr;
    u32 status;
    u32 vmid;
} AmdVmFault;

typedef struct GpuCtx {
    int used;
    int live;
    u8 dying;       /* 1 while teardown drain is in progress      */
    u8 used_sdma;   /* 1 if context submitted work to SDMA0       */
    u8 used_mec;    /* 1 if context submitted work to MEC0        */
    u8 used_gfx;    /* 1 if context submitted work to GFX0        */
    u8 quar_sticky; /* 1 if context hit unrecoverable TLB/ring quarantine */
    u32 gen;        /* monotonic context generation (CAPGPU-8)    */
    u32 vmid;       /* 0 = legacy VMID0, 1..7 = isolated 4-level VM */
    u32 pin_count;  /* active vm_pin entries owned by this ctx    */
    Process *owner;
    u64 fence_uva;
    u64 last_gfx_fence; /* last GFX0 fence issued by this context     */
    u64 last_mec_seq;   /* last MEC0 seq submitted on this context    */
    u64 last_gfx_seq;   /* last GFX0 seq submitted on this context    */
    u32 last_sdma_seq;  /* last SDMA0 seq submitted on this context   */
    u32 kib_next;       /* round-robin index for VMID 1..7 scratch IB */
    u64 quar_mec_seq;   /* pending quarantine MEC0 barrier fence      */
    u64 quar_gfx_seq;   /* pending quarantine GFX0 barrier fence      */
    u32 *kib_cpu[GPU_CTX_SCRATCH_IBS];
    u64 kib_pa[GPU_CTX_SCRATCH_IBS];
    u64 kib_fence[GPU_CTX_SCRATCH_IBS];
    AmdGpuVm vm; /* VMID 1..7 live page tables (or diag sim VM)*/
#if AMDGPU_DIAG
    AmdRing sdma;
    u64 host_next;
    u64 fence_seq;
#endif
    AmdVramAlloc *sim_vram; /* diag simulator VRAM allocator (non-live)   */
    GpuCtxPin *pins;        /* MAX_CTX_PINS entries (paged)               */
    GpuCtxVram *vrams;      /* MAX_CTX_VRAM entries (paged)               */
    GpuCtxVmap *vmaps;      /* MAX_CTX_VMAPS entries (paged)              */
    GpuCtxVmMap *vmmaps;    /* MAX_CTX_VMMAPS entries (paged, VMID1)      */
    GpuCtxIb ibs[MAX_CTX_IBS];
} GpuCtx;

/* Per-ASIC MMIO register layout (Navi 21 GC 10.3.0 vs Phoenix GC 11.0.1 / 11.0.4). */
typedef struct AmdRegMap {
    int is_gfx11;
    int use_rs64;
    int has_hdp_rdcache_inv;
    int has_vm_id_aper;
    u8 mp0_base_idx;
    u8 mp1_base_idx;
    u8 mmhub_base_idx;
    u8 dcn_num_pipes;
    u8 grbm_gfx_cntl_base;
    u8 cp_mec_cntl_base;
    u8 cp_me_cntl_base;
    u8 sh_mem_bases_base;
    u8 sh_mem_config_base;
    u8 user_sa_cfg_base;
    u8 user_rb_dis_base;
    u8 sdma0_f32_cntl_base;
    u32 grbm_gfx_cntl;
    u32 cp_mec_cntl;
    u32 cp_me_cntl;
    u32 sh_mem_bases;
    u32 sh_mem_config;
    u32 user_sa_cfg;
    u32 user_rb_dis;
    u32 sdma0_f32_cntl;
    u32 sdma0_utcl1_page;
    u32 sdma0_utcl1_rd_stat;
    u32 sdma0_utcl1_wr_stat;
    u32 rlc_bootload_status;
    u32 rlc_cp_schedulers;
    u32 rlc_csib_lo;
    u32 rlc_csib_hi;
    u32 rlc_csib_len;
    u32 rlc_spm_mc_cntl;
    u32 vm_l2_cntl5;
    u32 vm_ctx0_cntl;
    u32 vm_inv_eng0_req;
    u32 vm_inv_eng0_ack;
    u32 vm_inv_eng0_range_lo;
    u32 vm_inv_eng0_range_hi;
    u32 vm_ctx0_ptb_lo;
    u32 vm_ctx0_ptb_hi;
    u32 vm_ctx0_start_lo;
    u32 vm_ctx0_start_hi;
    u32 vm_ctx0_end_lo;
    u32 vm_ctx0_end_hi;
    u32 mc_vm_fb_offset;
    u32 mc_vm_sys_aper_def_lsb;
    u32 mc_vm_sys_aper_def_msb;
    u32 mc_vm_fb_loc_base;
    u32 mc_vm_fb_loc_top;
    u32 mc_vm_agp_top;
    u32 mc_vm_agp_bot;
    u32 mc_vm_agp_base;
    u32 mc_vm_sys_aper_lo;
    u32 mc_vm_sys_aper_hi;
    u32 mc_vm_l1_tlb_cntl;
    u32 mmhub_fb_loc_base;
    u32 mmhub_fb_loc_top;
    u32 mmhub_fb_offset;
    u32 mmhub_vm_l2_cntl;
    u32 mmhub_vm_ctx0_cntl;
    u32 nbio_bif_fb_en;
} AmdRegMap;

/* amdgpu.c */
extern AmdRegMap s_regs;
extern AmdGpuInfo s_hw_info;
extern volatile u32 *s_mmio;
extern u32 s_mmio_dwords;
extern volatile u32 *s_doorbell;
extern u64 s_vram_total_bytes;
#define AMD_FW_FILES 16 /* max firmware blobs per ASIC table */
extern AmdFwImage s_fw_imgs[AMD_FW_FILES];
void amdgpu_fill_regmap(AmdRegMap *m, int is_gfx11, u8 gc_rev);
int amdgpu_is_phoenix_id(u16 dev);
extern volatile u8 *s_stage_cpu;
extern u64 s_fb_start;
extern u64 s_fb_end;
extern u64 s_vram_base_off;
extern int s_psp_booted;
extern int s_psp_failed;
extern int s_psp_ring_ready;
extern u32 s_psp_fence;
extern u64 s_gart_start;
extern u64 s_gart_size;
extern int s_gart_ready;
extern volatile u32 *s_host_fence_va;
extern u64 s_host_fence_pa;
extern u64 s_host_fence_gva;
extern int s_sdma_ready;
extern u64 s_sdma_wptr;
extern u64 s_sdma_committed;
extern u32 s_sdma_rptr_cached;
extern u32 s_sdma_fence_seq;
extern int s_sdma_failed;
extern int s_mec_ready;
extern int s_mec_failed;
extern u64 s_mec_wptr;
extern u64 s_mec_committed;
extern u32 s_mec_rptr_cached;
extern int s_mec_static_init;
extern u64 s_mec_last_pgm;
extern u32 s_mec_last_rsrc1;
extern u32 s_mec_last_rsrc2;
extern u32 s_mec_last_rsrc3;
extern u32 s_mec_last_nt[3];
extern u64 s_mec_fence_seq;
extern int s_gfx_ready;
extern int s_gfx_failed;
extern u64 s_gfx_wptr;
extern u64 s_gfx_committed;
extern u32 s_gfx_rptr_cached;
extern u64 s_gfx_fence_seq;
extern u64 s_vmid_pdb2_pa[8];
extern int s_vmid_dirty[8];
extern Process *s_gpu_owner_proc;
extern int s_gpu_quiesced;
extern AmdPspCmdResp s_psp_cmd_tmp;
extern u8 s_ppt_tmp[2048];
void check_sc_firmware(void);
u32 u32_to_f32_bits(u32 n);
int amdgpu_stage_init(void);
int amdgpu_doorbell_init(void);
void stage_memcpy_to_vram(u64 stage_off, const void *src, usize bytes);
void amdgpu_print_ip_table(void);
void amdgpu_cmd_vramtest(void);
void amdgpu_cmd_regdump(void);
void amdgpu_fw_unload_all_locked(void);
void amdgpu_fw_unload_all(void);
void amdgpu_fwload_locked(void);
void amdgpu_cmd_fwload(void);

/* amdgpu_psp.c */
extern u64 s_rs64_pfp_start;
extern u64 s_rs64_me_start;
extern u64 s_rs64_mec_start;
void amdgpu_sleep_ms(u32 ms, void *chan);
int amdgpu_pspboot_locked(void);
int amdgpu_psp_ensure_dmub(void);
int amdgpu_cmd_pspboot(void);
int amdgpu_flush_gcvm_tlb(u32 vmid);
int amdgpu_vmid_set_pd(u32 vmid, u64 pdb2_pa);
int amdgpu_vmid_set_empty_pd(u32 vmid);
int amdgpu_vmid_disable(u32 vmid);
void amdgpu_query_vm_fault(PetraGpuVmFaultAbi *out, int clear);
void amdgpu_query_vm_fault_vmid(u32 vmid, PetraGpuVmFaultAbi *out, int clear);
int amdgpu_setup_gart(void);
int amdgpu_gart_map_dma(u64 gart_off, u64 host_pa, u64 npages, int writable);
int amdgpu_gart_map_user(u64 gart_off, u64 *as, u64 user_va, u64 npages);
int amdgpu_gart_unmap(u64 gart_off, u64 npages);
u32 sdma0_emit_barrier_fence(void);
int sdma0_wait_host_fence_ex(u32 expect, u32 timeout_ms, int ignore_killed, int mark_fail);
int sdma0_wait_host_fence(u32 expect, u32 timeout_ms);
u32 sdma0_submit_copy_host_fence(u64 dst_va, u64 src_va, u64 bytes);
u32 sdma0_submit_zero_chunk(u64 dst_mc, u64 bytes);
int sdma0_zero_vram_unlocked(u64 vpa, u64 sz);
int amdgpu_sdma0_init(void);
int sdma0_wait_u32(volatile u32 *ptr, u32 expect, u32 timeout_ms);
void amdgpu_cmd_dmatest(void);

/* amdgpu_compute.c */
extern const u32 k_gfx1030_nop_shader[1];
void mec0_acquire_mem_all(void);
void mec0_release_mem64(u64 dst_mc, u64 seq);
void mec0_commit(void);
int mec0_ensure_space_ex(u32 need_dw, int mark_fail);
int mec0_ensure_space(u32 need_dw);
u64 mec0_emit_barrier_fence(void);
int amdgpu_gc_common_init(void);
int amdgpu_mec0_init(void);
int mec0_wait_fence_ex(u64 expect, u32 timeout_ms, int ignore_killed, int mark_fail);
int mec0_wait_fence(u64 expect, u32 timeout_ms);
int mec0_submit_dispatch_ex(const PetraGpuDispatchAbi *d, int emit_fence, u64 *fence_out,
                            int mark_fail);
int mec0_submit_dispatch(const PetraGpuDispatchAbi *d, int emit_fence, u64 *fence_out);
u32 mec0_compile_ib(const PetraGpuDispatchAbi *descs, u32 count, volatile u32 *out, u32 cap_dw);
int mec0_submit_vmid0_ib(u64 ib_mc, u32 dw_count, u64 *fence_out);
int mec0_submit_ibs(u32 vmid, const PetraGpuCsIbAbi *ibs, u32 count, u64 *fence_out);
void amdgpu_disp_on_mec_reset(void);
int amdgpu_gfx0_init(void);
u64 gfx0_emit_barrier_fence(void);
int gfx0_wait_fence_ex(u64 expect, u32 timeout_ms, int ignore_killed, int mark_fail);
int gfx0_wait_fence(u64 expect, u32 timeout_ms);
int gfx0_submit_ibs(u32 vmid, const PetraGpuCsIbAbi *ibs, u32 count, u64 *fence_out);
void gfx0_dump_hang(const char *tag);
void amdgpu_query_hw_info(PetraGpuHwInfoAbi *out);
void amdgpu_cmd_compute(void);
void amdgpu_cmd_gfxtest(void);

/* amdgpu_smu.c */
extern int s_smu_boost_active;
extern u32 s_smu_idle_gfx_mhz;
extern Thread *s_smu_owner;
extern struct Process *s_smu_owner_proc;
extern int s_smu_depth;
extern u32 s_guard_hot_c, s_guard_edge_c;
extern int s_guard_on;
extern int s_guard_started;
extern u32 s_guard_lo, s_guard_hi;
extern u32 s_guard_cap;
extern u32 s_guard_min_sent, s_guard_max_sent;
extern int s_guard_floor_idle;
extern u64 s_guard_last_work;
extern u64 s_guard_last_poll;
extern u32 s_guard_trips;
extern u16 s_guard_edge_seen, s_guard_hot_seen;
int smu_send_msg(u32 msg, u32 param, u32 *out_arg);
int smu13_enable_gfx_imu(void);
int smu13_disallow_gfxoff(void);
int smu13_ensure_disp_clocks(u32 pclk_khz);
int smu_get_dpm_minmax(u32 clk_id, u32 *min_mhz, u32 *max_mhz, u32 *nlevels);
void amdgpu_cmd_clocks_ex(int dump_raw);
void amdgpu_cmd_vbios(int save_file);
int amdgpu_vbios_find_image(const u8 **image_out, u32 *size_out, int verbose);

/* Shared DCN 3.0 / 3.1.4 mode timing descriptor and bit fields (amdgpu_display.c, amdgpu_hdmi.c,
 * amdgpu_smu.c) */
#define AMDGPU_DMCUB_FW_FILE      "dcn_3_1_4_dmcub.bin"
#define DCN3_MAX_MODES            16
#define DC_EDID_BLOCK_SIZE        128u
#define HDMI_INFO_PKT_SIZE        36u
#define HDMI_14_TMDS_MAX_PCLK_KHZ 340000u
#define HDMI_20_TMDS_MAX_PCLK_KHZ 600000u
#define HDMI_MIN_PCLK_KHZ         20000u
#define CTA_EXT_TAG               0x02u
#define CTA_DATA_START_OFFSET     4u
#define CTA_DTD_OFFSET_MAX        127u

/* Shared DCN 3.0 / 3.1.4 HUBP, OTG, VTG, DIG, HDMI, and DENTIST bit fields */
#define DCN3_REG_HI16_SHIFT                                      16u
#define DCN3_HUBP_CNTL_BLANK_EN                                  (1u << 0)
#define DCN3_HUBP_VP_WIDTH_MASK                                  0x3FFFu
#define DCN3_HUBP_VP_HEIGHT_MASK                                 0x3FFFu
#define DCN3_HUBPREQ_ADDR_HI_MASK                                0xFFFFu
#define DCN3_OTG_MASTER_EN                                       (1u << 0)
#define DCN3_OTG_TOTAL_MASK                                      0x7FFFu
#define VTG0_CONTROL__VTG0_ENABLE_MASK                           (1u << 31)
#define OTG0_OTG_VSTARTUP_PARAM__VSTARTUP_START_MASK             0x3FFu
#define OTG0_PIXEL_RATE_CNTL__DP_DTO0_ENABLE_MASK                (1u << 4)
#define OTG0_OTG_CONTROL__OTG_CURRENT_MASTER_EN_STATE_MASK       (1u << 16)
#define OTG0_OTG_MASTER_UPDATE_LOCK__OTG_MASTER_UPDATE_LOCK_MASK 1u
#define OTG0_OTG_H_SYNC_A_CNTL__OTG_H_SYNC_A_POL_MASK            1u
#define OTG0_OTG_V_SYNC_A_CNTL__OTG_V_SYNC_A_POL_MASK            1u
#define HUBP0_DCHUBP_CNTL__HUBP_NO_OUTSTANDING_REQ_MASK          (1u << 1)
#define HUBP0_DCHUBP_CNTL__HUBP_TIMEOUT_STATUS_CLEAR_MASK        (1u << 26)
#define HUBP0_DCHUBP_CNTL__HUBP_UNDERFLOW_CLEAR_MASK             (1u << 31)
#define DIG0_DIG_BE_EN_CNTL__DIG_ENABLE_MASK                     1u
#define DIG0_DIG_BE_CNTL__DIG_FE_SOURCE_SELECT__SHIFT            8u
#define DIG0_DIG_BE_CNTL__DIG_MODE__SHIFT                        16u
#define DIG0_DIG_BE_CNTL__DIG_HPD_SELECT__SHIFT                  28u
#define DIG0_DIG_BE_CNTL__DIG_HPD_SELECT_MASK                    7u
#define DIG_BE_TMDS_HDMI_MODE                                    3u
#define DIG0_DIG_FE_CNTL__DIG_SOURCE_SELECT_MASK                 7u
#define DIG0_DIG_FE_CNTL__DIG_SYMCLK_FE_ON_MASK                  (1u << 24)
#define DIG0_HDMI_CONTROL__HDMI_KEEPOUT_MODE_MASK                (1u << 0)
#define DIG0_HDMI_CONTROL__HDMI_NO_EXTRA_NULL_PACKET_FILLED_MASK (1u << 3)
#define DIG0_HDMI_CONTROL__HDMI_PACKET_GEN_VERSION_MASK          (1u << 4)
#define DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_NULL_SEND_MASK        (1u << 0)
#define DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_GC_SEND_MASK          (1u << 4)
#define DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_GC_CONT_MASK          (1u << 5)
#define DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_ACP_SEND_MASK         (1u << 12)
#define DIG0_HDMI_GC__HDMI_GC_AVMUTE_MASK                        1u
#define DENTIST_BASE_DID_2                                       64u
#define DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK      0x7Fu
#define DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_RDIVIDER__SHIFT    8u
#define DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_RDIVIDER_MASK      0x7Fu

static inline int hz_within_tolerance(u32 actual_hz, u32 target_hz, u32 tolerance_hz)
{
    return actual_hz + tolerance_hz >= target_hz && actual_hz <= target_hz + tolerance_hz;
}

typedef struct Dcn3Timing {
    u32 h_active;
    u32 h_total;
    u32 h_front_porch;
    u32 h_sync_width;
    u32 v_active;
    u32 v_total;
    u32 v_front_porch;
    u32 v_sync_width;
    u32 pclk_khz;
    u32 hz;             /* rounded integer Hz */
    u8 h_sync_positive; /* 1 = positive HSYNC */
    u8 v_sync_positive; /* 1 = positive VSYNC */
    u8 from_edid;       /* 1 = EDID DTD/DisplayID/CTA, 0 = synthesized */
    u8 link_ok;         /* 1 = fits the active DP or HDMI link limit */
} Dcn3Timing;

typedef struct Dcn314HdmiDlgRegs {
    u32 ref_freq_to_pix_freq;
    u32 refcyc_per_htotal;
    u32 refcyc_h_blank_end;
    u32 dlg_vblank_end;
    u32 min_dst_y_next_start;
    u32 refcyc_per_line_delivery;
} Dcn314HdmiDlgRegs;

enum {
    HDMI_OLD_ALLOC_QUARANTINE = 0, /* GPU fence busy: leave quarantined in VRAM */
    HDMI_OLD_ALLOC_DEFER = 1,      /* pipe restore incomplete: free on next successful restore */
    HDMI_OLD_ALLOC_FREE = 2,       /* new/baseline surface latched & GPU idle: free + drain */
};

enum {
    HDMI_RESTORE_FAILED = 0,
    HDMI_RESTORE_PIPE_ONLY = 1, /* baseline pipe latched and enabled, but SCDC failed */
    HDMI_RESTORE_OK = 2,
};

enum {
    HDMI_APPLY_RESTORE_FAILED = -3,
    HDMI_APPLY_RESTORE_PIPE_ONLY = -2,
    HDMI_APPLY_REVERTED_BASELINE = -1,
    HDMI_APPLY_NO_CHANGE = 0,
    HDMI_APPLY_OK = 1,
};

/* amdgpu_hdmi.c */
int dcn314_i2c_read_edid_block(u32 ddc_line, u32 block_index, u8 out_block[DC_EDID_BLOCK_SIZE]);
int dcn314_hdmi_probe_ddc(u32 hpd_hint, u8 edid0_out[DC_EDID_BLOCK_SIZE], u32 *ddc_out);
int amdgpu_hdmi_edid_checksum_ok(const u8 block[DC_EDID_BLOCK_SIZE]);
int amdgpu_hdmi_parse_cta_vics(const u8 ext_block[DC_EDID_BLOCK_SIZE], Dcn3Timing *modes_out,
                               int max_modes, int *has_audio_out);
int amdgpu_hdmi_parse_cta_hf_vsdb(const u8 ext_block[DC_EDID_BLOCK_SIZE], u32 *max_tmds_khz_out,
                                  int *scdc_present_out);
const Dcn3Timing *amdgpu_hdmi_find_timing(const Dcn3Timing *modes, int count, u32 width, u32 height,
                                          u32 hz);
const Dcn3Timing *amdgpu_hdmi_match_mode_by_totals(const Dcn3Timing *modes, int count, u32 h_total,
                                                   u32 v_total, u32 measured_hz);
void amdgpu_hdmi_build_avi_infoframe(u32 width, u32 height, u32 hz,
                                     u8 out_packet[HDMI_INFO_PKT_SIZE]);
int dcn3_hdmi_program_avi_infoframe(u32 dig_fe, u32 dig_shift, u32 width, u32 height, u32 hz);
u32 amdgpu_hdmi_exact_pclk_100hz(u32 width, u32 height, u32 hz, u32 measured_pclk_100hz,
                                 u32 known_edid_pclk_khz);
void dcn314_hdmi_calc_dlg_regs(const Dcn3Timing *timing, u32 refclk_khz,
                               Dcn314HdmiDlgRegs *registers_out);
int dcn314_dmub_init(void);
void dcn314_dmub_dump_status(void);
int dcn314_hdmi_save_baseline(u32 pipe, u32 otg, u32 dig_be, u32 dig_fe, u32 width, u32 height,
                              u32 pitch, u32 hz, u32 pclk_khz, u64 buf0_mc);
void dcn314_hdmi_set_ddc_line(u32 ddc_line);
int dcn314_hdmi_apply_timing(u32 pipe, u32 otg, u32 dig_be, u32 dig_fe, u32 hpd_select,
                             const Dcn3Timing *timing, u32 new_pitch, u64 new_buf_mc,
                             u32 cur_pclk_khz);
int dcn314_hdmi_restore_baseline(u32 cur_pclk_khz);
void dcn314_hdmi_restore_gop_surface_atomic(u32 pipe);
int dcn314_hdmi_has_baseline(void);
int amdgpu_hdmi_choose_old_alloc_action(int gpu_idle, int pipe_latched);
void dcn314_hdmi_get_baseline_mode(u32 *width_out, u32 *height_out, u32 *pitch_out, u32 *hz_out,
                                   u32 *pclk_khz_out, u64 *buf0_mc_out);
int amdgpu_hdmi_selftest(void);
int smu13_lower_disp_clocks(u32 pclk_khz);
int smu_try_enter(void);
int smu_read_temps(u16 *pwr_out, u16 *edge_out, u16 *hot_out);
void amdgpu_cmd_boost(int mode, u32 target_gfx_mhz);
void amdgpu_cmd_freq(u32 mhz);
void gpu_guard_print(void);
void gpu_guard_start(void);
void gpu_guard_stop(void);

/* amdgpu_psp.c -- live VRAM/GART allocators, withheld span retry, & engine bring-up */
extern AmdVramAlloc *s_live_vram_vis;
extern AmdVramAlloc *s_live_vram_hi;
extern AmdVramAlloc *s_live_gart;
extern int s_vram_reclaim_busy;
int amdgpu_live_allocators_init(void);
int amdgpu_live_ensure(int need_gfx);
void gpu_withhold_vram_locked(int visible, u64 pa, u64 sz);
void gpu_maybe_free_allocators_locked(void);
void gpu_retry_withheld_vram(void);

/* amdgpu_syscall.c */
extern KMutex s_gpu_mtx;
extern GpuCtx *s_ctxs[MAX_GPU_CTXS];
extern int s_vmid0_allow_all;
int amdgpu_has_quarantined_vmid(void);

static inline u16 disc_checksum(const u8 *data, usize len)
{
    u16 sum = 0;
    for (usize i = 0; i < len; i++) {
        sum = (u16)(sum + data[i]);
    }
    return sum;
}

#if AMDGPU_DIAG
static inline u32 i32_to_f32_bits(i32 v)
{
    if (v == 0) {
        return 0u;
    }

    if (v < 0) {
        return 0x80000000u | u32_to_f32_bits((u32)(-v));
    }

    return u32_to_f32_bits((u32)v);
}
#endif

static inline u32 mmio_r32(u32 reg)
{
    if (!s_mmio || reg >= s_mmio_dwords) {
        return 0xFFFFFFFFu;
    }

    return s_mmio[reg];
}

static inline void mmio_w32(u32 reg, u32 val)
{
    if (!s_mmio || reg >= s_mmio_dwords) {
        return;
    }

    s_mmio[reg] = val;
}

static inline int ip_reg(u16 hwid, u8 inst, u8 base_idx, u32 off, u32 *reg_out)
{
    const AmdDiscIp *ip = amdgpu_find_ip(hwid, inst);
    if (!ip || base_idx >= ip->num_bases) {
        return 0;
    }

    *reg_out = ip->base[base_idx] + off;
    return 1;
}

static inline u32 ip_r32(u16 hwid, u8 base_idx, u32 off)
{
    u32 r = 0;
    return ip_reg(hwid, 0, base_idx, off, &r) ? mmio_r32(r) : 0xFFFFFFFFu;
}

static inline void ip_w32(u16 hwid, u8 base_idx, u32 off, u32 val)
{
    u32 r = 0;
    if (ip_reg(hwid, 0, base_idx, off, &r)) {
        mmio_w32(r, val);
    }
}

static inline void amdgpu_read_vm_fault_raw(AmdVmFault *out)
{
    u32 fstat = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_STATUS);
    u32 flo = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_ADDR_LO32);
    u32 fhi = ip_r32(HWID_GC, 0, GC_VM_L2_FAULT_ADDR_HI32);
    out->valid = (fstat != 0u && fstat != 0xFFFFFFFFu);
    out->status = fstat;
    out->vmid = (fstat >> GCVM_L2_PROTECTION_FAULT_STATUS__VMID__SHIFT) & 0xFu;
    out->fault_addr = (((u64)fhi << 32) | (u64)flo) << 12;
}

static inline void amdgpu_hdp_flush(void)
{
    _mm_sfence();
    ip_w32(HWID_NBIF, 2, NBIO_HDP_FLUSH_CNTL, 0u);
    (void)ip_r32(HWID_NBIF, 2, NBIO_HDP_FLUSH_CNTL);
}

static inline void amdgpu_hdp_invalidate(void)
{
    if (s_regs.has_hdp_rdcache_inv) {
        ip_w32(HWID_HDP, 0, HDP_READ_CACHE_INVALIDATE, 1u);
        (void)ip_r32(HWID_HDP, 0, HDP_READ_CACHE_INVALIDATE);
    }

    _mm_lfence();
}

/* RULES 3.5: after a ring wait times out, no further packet or doorbell is written
   to that ring. No reset path exists; the flag stays set until reboot. */
static inline void ring_mark_failed(int *flag, const char *ring, const char *why)
{
    if (!*flag) {
        kprintf("amdgpu: %s ring marked failed (%s); further submits return 0 until reboot\n", ring,
                why);
    }

    *flag = 1;
}

static inline void gpu_mark_all_rings_failed(const char *why)
{
    ring_mark_failed(&s_sdma_failed, "SDMA0", why);
    ring_mark_failed(&s_mec_failed, "MEC0", why);
    ring_mark_failed(&s_gfx_failed, "GFX0", why);
}

static inline void amdgpu_write_doorbell64(u32 dw_index, u64 val)
{
    if (!s_doorbell || (u64)(dw_index + 2) * 4 > s_hw_info.doorbell_size) {
        return;
    }

    _mm_sfence();
    *(volatile u64 *)(s_doorbell + dw_index) = val;
    _mm_sfence();
}

static inline void stage_zero_vram(u64 stage_off, usize bytes)
{
    volatile u32 *dst32 = (volatile u32 *)(s_stage_cpu + stage_off);
    usize dw = bytes / 4;
    for (usize i = 0; i < dw; i++) {
        dst32[i] = 0u;
    }
    for (usize i = dw * 4; i < bytes; i++) {
        s_stage_cpu[stage_off + i] = 0u;
    }
}

static inline u64 stage_mc_addr(u64 stage_off) { return s_fb_start + VRAM_STAGE_OFF + stage_off; }

static inline u64 stage_vram_pa(u64 stage_off)
{
    return s_vram_base_off + VRAM_STAGE_OFF + stage_off;
}

/* Yield the BKL when a device wait exceeds 1 ms so interrupts and other CPUs keep
   running (RULES 5.2). Falls back to udelay only if called from an idle context. */
void amdgpu_clflush_pt_range(const void *va, usize bytes);

static inline void amdgpu_poll_pause(u64 t0_us, u32 spin_us, void *chan)
{
    if (time_us() - t0_us < 1000ull || sched_is_idle()) {
        udelay(spin_us);
    } else {
        sched_sleep(chan, 1);
    }
}

static inline void mec0_push(u32 dw)
{
    volatile u32 *ring = (volatile u32 *)(s_stage_cpu + STAGE_MEC_RING_OFF);
    ring[s_mec_wptr & STAGE_MEC_RING_MASK] = dw;
    s_mec_wptr++;
}

/* Write the doorbell for every packet emitted so far. Called at the end of each
   ring-3 submit call, so no packet waits in the ring for a later call. */
static inline void mec0_flush(void)
{
    if (!s_mec_failed && s_mec_wptr != s_mec_committed) {
        mec0_commit();
    }
}

static inline u64 mec0_fence_mc(void)
{
    if (s_gart_ready && s_host_fence_va) {
        return s_host_fence_gva + PETRAGPU_FENCE_MEC_OFF;
    }

    return stage_mc_addr(STAGE_MEC_WB_OFF + 0xC0);
}

static inline void smu_enter(void)
{
    while (!smu_try_enter()) {
        sched_sleep(&s_smu_owner, 1);
    }
}

static inline int smu_enter_timeout(u32 timeout_ms)
{
    u64 wait_ticks = ((u64)timeout_ms * (u64)HZ + 999ull) / 1000ull;
    if (timeout_ms && !wait_ticks) {
        wait_ticks = 1;
    }

    u64 deadline = g_ticks + wait_ticks;
    while (!smu_try_enter()) {
        if (g_ticks >= deadline) {
            return 0;
        }

        sched_sleep(&s_smu_owner, 1);
    }
    return 1;
}

static inline void smu_leave(void)
{
    if (--s_smu_depth > 0) {
        return;
    }

    s_smu_depth = 0;
    s_smu_owner = NULL;
    s_smu_owner_proc = NULL;
    sched_wake(&s_smu_owner);
}

static inline int gpu_active_ctx_count(void)
{
    int n = 0;
    for (int i = 0; i < MAX_GPU_CTXS; i++) {
        if (s_ctxs[i] && s_ctxs[i]->used) {
            n++;
        }
    }
    return n;
}

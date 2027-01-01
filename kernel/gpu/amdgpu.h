/* amdgpu.h -- AMD RX 6900 XT (Navi 21 / Sienna Cichlid / RDNA 2 / GFX10.3)
 * GPU compute foundation: PCIe/ReBAR probe, firmware header validation,
 * 4-level GFX10 GPUVM page tables, SDMA 5.2 & MEC PM4 packet builders.
 */
#pragma once
#include "disk.h"
#include "gpudev.h"
#include "petragpu_abi.h"

/* Set to 0 to strip bring-up diagnostics, selftest, and simulator helpers. */
#ifndef AMDGPU_DIAG
#define AMDGPU_DIAG 1
#endif

#define PCI_VENDOR_AMD        0x1002u
#define AMD_PCI_CLASS_DISPLAY 0x03
#define AMD_PCI_CAP_MSI       0x05
#define AMD_PCI_CAP_MSIX      0x11
#define AMD_PCI_CFG_REV_ID    0x08u

/* Navi 21 (Sienna Cichlid, RDNA 2 / GFX10.3.0 / gfx1030) PCI device IDs */
#define PCI_DEV_NAVI21_XTX      0x73BFu /* RX 6900 XT / RX 6800 XT / RX 6800 */
#define PCI_DEV_NAVI21_XTXH     0x73AFu /* RX 6900 XT XTXH (binned)          */
#define PCI_DEV_NAVI21_KXTX     0x73A5u /* RX 6950 XT                        */
#define PCI_DEV_NAVI21_PRO_W68  0x73ABu /* Radeon PRO W6800                  */
#define PCI_DEV_NAVI21_PRO_V620 0x73A1u /* Radeon PRO V620                   */
#define PCI_DEV_NAVI21_PRO_W69  0x73A3u /* Radeon PRO W6900X                 */

/* Phoenix / Hawk Point (RDNA 3 / GFX11.0.1 & GFX11.0.4 / gfx1103) APU PCI IDs */
#define PCI_DEV_PHOENIX_1  0x15BFu /* Radeon 780M / 760M (Phoenix 1)    */
#define PCI_DEV_PHOENIX_2  0x15C8u /* Radeon 740M (Phoenix 2)           */
#define PCI_DEV_HAWK_POINT 0x1900u /* Radeon 780M / 760M (Hawk Point)   */

/* ------------------------------------------- GFX10.3 GPUVM PTE/PDE bits */
#define GPU_PAGE_SIZE               4096ull
#define AMDGPU_GPU_PAGE_SHIFT       12
#define GPU_PTE_VALID               (1ull << 0)
#define GPU_PTE_SYSTEM              (1ull << 1) /* 1 = host RAM (GTT), 0 = VRAM      */
#define GPU_PTE_SNOOPED             (1ull << 2) /* PCIe cache-coherent snoop         */
#define GPU_PTE_EXE                 (1ull << 4) /* shader executable                 */
#define GPU_PTE_READ                (1ull << 5)
#define GPU_PTE_WRITE               (1ull << 6)
#define GPU_PTE_FRAG(f)             (((u64)(f) & 0x1Full) << 7)
#define GPU_PTE_ADDR_MASK           0x0000FFFFFFFFF000ull
#define AMDGPU_PTE_MTYPE_NV10_SHIFT 48
#define GPU_PTE_MTYPE_NV10(m)       (((u64)(m) & 7ull) << AMDGPU_PTE_MTYPE_NV10_SHIFT)
#define GPU_PTE_PRT                 (1ull << 51)
#define GPU_PDE_BFS(a)              (((u64)(a) & 0x1Full) << 59)

#define GPU_MTYPE_NC 0u /* Non-coherent                      */
#define GPU_MTYPE_WC 1u /* Write-combining                   */
#define GPU_MTYPE_CC 2u /* Cache-coherent                    */
#define GPU_MTYPE_UC 3u /* Uncached                          */

/* ------------------------------------------- SDMA 5.2 (Navi 21) opcodes */
#define SDMA_OP_NOP             0x00u
#define SDMA_OP_COPY            0x01u
#define SDMA_SUBOP_COPY_LINEAR  0x00u
#define SDMA_OP_WRITE           0x02u
#define SDMA_SUBOP_WRITE_LINEAR 0x00u
#define SDMA_OP_FENCE           0x05u
#define SDMA_OP_TRAP            0x06u
#define SDMA_OP_GCR_REQ         0x11u
#define SDMA_FENCE_MTYPE_UC     (3u << 16)

/* ------------------------------------------- PM4 Type-3 (MEC / GFX10.3)
 * Opcodes and bit fields cross-checked against Linux 6.12 drivers/gpu/drm/amd/amdgpu/
 * (nvd.h, gfx_v10_0.c, sdma_v5_2.c, navi10_sdma_pkt_open.h, gc_10_3_0_sh_mask.h). */
#define PM4_TYPE3(op, n_args) \
    ((3u << 30) | ((((u32)(n_args) - 1u) & 0x3FFFu) << 16) | (((u32)(op) & 0xFFu) << 8))
#define PM4_OP_NOP                  0x10u
#define PM4_OP_SET_BASE             0x11u
#define PM4_OP_CLEAR_STATE          0x12u
#define PM4_OP_DISPATCH_DIRECT      0x15u
#define PM4_OP_CONTEXT_CONTROL      0x28u
#define PM4_OP_INDIRECT_BUFFER_CNST 0x33u
#define PM4_OP_WRITE_DATA           0x37u
#define PM4_OP_INDIRECT_BUFFER      0x3Fu
#define PM4_OP_PFP_SYNC_ME          0x42u
#define PM4_OP_EVENT_WRITE          0x46u
#define PM4_OP_RELEASE_MEM          0x49u
#define PM4_OP_PREAMBLE_CNTL        0x4Au
#define PM4_OP_ACQUIRE_MEM          0x58u
#define PM4_OP_SET_CONTEXT_REG      0x69u
#define PM4_OP_SET_SH_REG           0x76u
#define PM4_OP_SET_UCONFIG_REG      0x79u
#define PM4_OP_SET_RESOURCES        0xA0u
#define PM4_OP_MAP_QUEUES           0xA2u
#define PM4_OP_UNMAP_QUEUES         0xA3u

#define PM4_PREAMBLE_BEGIN_CLEAR_STATE (2u << 28)
#define PM4_PREAMBLE_END_CLEAR_STATE   (3u << 28)
#define PM4_SET_BASE_CE_PARTITION      3u
#define PM4_SET_CONTEXT_REG_START      0x0000A000u

#define PM4_NOP_SINGLE_DW                   0xFFFF1000u /* PACKET3(NOP, 0x3FFF): 1-dw NOP (nvd.h) */
#define PM4_EVENT_CS_PARTIAL_FLUSH          7u          /* VGT_EVENT_TYPE CS_PARTIAL_FLUSH        */
#define PM4_EVENT_INDEX_PARTIAL_FLUSH       (4u << 8)   /* EVENT_WRITE EVENT_INDEX(4)             */
#define PM4_IB_VALID                        (1u << 23)  /* INDIRECT_BUFFER_VALID (nvd.h)          */
#define PACKET3_INDIRECT_BUFFER__IB_SIZE    0xFFFFFu
#define PACKET3_INDIRECT_BUFFER__VMID(x)    (((u32)(x) & 0xFu) << 24)
#define CACHE_FLUSH_AND_INV_TS_EVENT        0x14u
#define BOTTOM_OF_PIPE_TS                   0x28u
#define PACKET3_RELEASE_MEM_EVENT_INDEX(x)  (((u32)(x)) << 8)
#define PACKET3_RELEASE_MEM_GCR_GLM_WB      (1u << 12)
#define PACKET3_RELEASE_MEM_GCR_GLM_INV     (1u << 13)
#define PACKET3_RELEASE_MEM_GCR_GL2_INV     (1u << 20)
#define PACKET3_RELEASE_MEM_GCR_GL2_WB      (1u << 21)
#define PACKET3_RELEASE_MEM_GCR_SEQ         (1u << 22)
#define PACKET3_RELEASE_MEM_CACHE_POLICY(x) (((u32)(x)) << 25)
#define PACKET3_RELEASE_MEM_INT_SEL(x)      (((u32)(x)) << 24)
#define PACKET3_RELEASE_MEM_DATA_SEL(x)     (((u32)(x)) << 29)
#define PM4_WRITE_DATA_DST_TC_L2            (5u << 8)   /* WRITE_DATA_DST_SEL(5) TC_L2 (nvd.h)    */
#define PM4_WRITE_DATA_WR_CONFIRM           (1u << 20)  /* WRITE_DATA WR_CONFIRM (nvd.h)          */
#define PM4_DISPATCH_INIT_WAVE32            0x00008005u /* COMPUTE_SHADER_EN|FORCE_START|CS_W32_EN*/

/* GFX10.3 GCR_CNTL bit fields (gc_10_3_0_sh_mask.h / navi10_sdma_pkt_open.h) */
#define GCR_CNTL_GLI_INV_ALL (1u << 0)  /* bits 1:0 = 1: invalidate all I$   */
#define GCR_CNTL_GLM_WB      (1u << 4)  /* bit 4: metadata writeback         */
#define GCR_CNTL_GLM_INV     (1u << 5)  /* bit 5: metadata invalidate        */
#define GCR_CNTL_GLK_WB      (1u << 6)  /* bit 6: scalar L0 (K$) writeback   */
#define GCR_CNTL_GLK_INV     (1u << 7)  /* bit 7: scalar L0 (K$) invalidate  */
#define GCR_CNTL_GLV_INV     (1u << 8)  /* bit 8: vector L0 (V$) invalidate  */
#define GCR_CNTL_GL1_INV     (1u << 9)  /* bit 9: GL1 cache invalidate       */
#define GCR_CNTL_GL2_INV     (1u << 14) /* bit 14: GL2 cache invalidate      */
#define GCR_CNTL_GL2_WB      (1u << 15) /* bit 15: GL2 cache writeback       */
#define GCR_CNTL_SEQ         (1u << 16) /* bit 16: sequential ordering       */

/* GFXHUB 2.1 / 3.0 GCMC_VM_MX_L1_TLB_CNTL bit fields (gfxhub_v2_1.c / gfxhub_v3_0.c) */
#define L1_TLB_ENABLE                (1u << 0)   /* ENABLE_L1_TLB                   */
#define L1_TLB_SYS_ACCESS_NOT_IN_SYS (3u << 3)   /* SYSTEM_ACCESS_MODE = 3          */
#define L1_TLB_SYS_UNMAPPED_MASK     (1u << 5)   /* SYSTEM_APERTURE_UNMAPPED_ACCESS */
#define L1_TLB_ENABLE_ADV_DRV        (1u << 6)   /* ENABLE_ADVANCED_DRIVER_MODEL    */
#define L1_TLB_ECO_BITS_MASK         (0xFu << 7) /* ECO_BITS (bits 10:7)            */
#define L1_TLB_MTYPE_SHIFT           11u         /* MTYPE field shift (bits 13:11)  */
#define L1_TLB_MTYPE_MASK            (7u << 11)  /* MTYPE field mask                */

/* GFX10.3 MEC1 HQD control bit fields (gfx_v10_0.c / gc_10_3_0_sh_mask.h) */
#define HQD_PQ_RPTR_BLOCK_SHIFT   8u         /* RPTR_BLOCK_SIZE (bits 13:8)     */
#define HQD_PQ_UNORD_DISPATCH     (1u << 28) /* UNORD_DISPATCH                  */
#define HQD_PQ_PRIV_STATE         (1u << 30) /* PRIV_STATE                      */
#define HQD_PQ_KMD_QUEUE          (1u << 31) /* KMD_QUEUE                       */
#define HQD_DB_ENABLE             (1u << 30) /* DOORBELL_EN                     */
#define HQD_IB_MIN_IB_AVAIL_SHIFT 20u        /* MIN_IB_AVAIL_SIZE (bits 22:20)  */

#define PM4_SH_REG_BASE 0x00002C00u
#define PM4_SH_REG_END  0x00003000u

/* GFX10.3 (RDNA 2 / gfx1030) Compute SH registers (dword offsets) */
#define AMD_COMPUTE_DISPATCH_INITIATOR                     0x00002E00u
#define COMPUTE_DISPATCH_INITIATOR__COMPUTE_SHADER_EN_MASK 0x00000001u
#define AMD_COMPUTE_NUM_THREAD_X                           0x00002E07u
#define AMD_COMPUTE_NUM_THREAD_Y                           0x00002E08u
#define AMD_COMPUTE_NUM_THREAD_Z                           0x00002E09u
#define AMD_COMPUTE_PGM_LO                                 0x00002E0Cu
#define AMD_COMPUTE_PGM_HI                                 0x00002E0Du
#define AMD_COMPUTE_PGM_RSRC1                              0x00002E12u
#define AMD_COMPUTE_PGM_RSRC2                              0x00002E13u
#define AMD_COMPUTE_RESOURCE_LIMITS                        0x00002E15u
#define AMD_COMPUTE_STATIC_SE0                             0x00002E16u
#define AMD_COMPUTE_STATIC_SE1                             0x00002E17u
#define AMD_COMPUTE_STATIC_SE2                             0x00002E19u
#define AMD_COMPUTE_STATIC_SE3                             0x00002E1Au
#define AMD_COMPUTE_PGM_RSRC3                              0x00002E28u
#define AMD_COMPUTE_USER_DATA_0                            0x00002E40u

/* GFX10.3 COMPUTE_PGM_RSRC1 privilege/debug/mode bits (gc_10_3_0_sh_mask.h) */
#define AMD_COMPUTE_PGM_RSRC1_PRIV        (1u << 20)
#define AMD_COMPUTE_PGM_RSRC1_DEBUG_MODE  (1u << 22)
#define COMPUTE_PGM_RSRC1_WGP_ORDERED     ((1u << 29) | (1u << 30) | (1u << 31))
#define COMPUTE_PGM_RSRC1_SGPRS_SHIFT     6u
#define COMPUTE_PGM_RSRC1_WGP_MODE        (1u << 29)
#define COMPUTE_PGM_RSRC1_MEM_ORDERED     (1u << 30)
#define COMPUTE_PGM_RSRC1_FWD_PROGRESS    (1u << 31)
#define COMPUTE_PGM_RSRC2_USER_SGPR_SHIFT 1u
#define COMPUTE_PGM_RSRC2_TGID_X_EN       (1u << 7)
#define COMPUTE_PGM_RSRC2_TGID_Y_EN       (1u << 8)

/* Core BAR5 MMIO register dword offsets (verified from Linux 6.12 amdgpu headers) */
#define AMD_MM_INDEX             0x0000u /* bit 31 = 0x80000000 -> VRAM aper */
#define MM_INDEX__MM_APER_MASK   0x80000000u
#define AMD_MM_DATA              0x0001u
#define AMD_MM_INDEX_HI          0x0006u       /* vram_byte_offset >> 31           */
#define AMD_RCC_CONFIG_MEMSIZE   0x0DE3u       /* total VRAM size in MB (NBIO b2+c3) */
#define AMD_DISCOVERY_TMR_OFFSET (64ull << 10) /* IP Discovery at VRAM_END - 64 KB */
#define AMD_DISCOVERY_MAX_BYTES  (16u << 10)   /* max binary size to read          */

/* NBIO 2.3 / 3.3 offsets (relative to HWID_NBIF base[2] = 0x0d20) */
#define NBIO_RCC_DOORBELL_APER_EN 0x00C0u /* bit 0 = BIF_DOORBELL_APER_EN     */
#define RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN_MASK 1u
#define NBIO_RCC_CONFIG_MEMSIZE                                       0x00C3u
#define NBIO_HDP_FLUSH_CNTL       0x00F7u /* BIF_BX_PF_HDP_MEM_COHERENCY_FLUSH */
#define NBIO_BIF_FB_EN            0x00FFu /* bits 0..1 = READ_EN | WRITE_EN   */
#define NBIO_GPU_HDP_FLUSH_REQ    0x0106u
#define NBIO_GPU_HDP_FLUSH_DONE   0x0107u
#define NBIO_SDMA0_DOORBELL_RANGE 0x01D0u /* OFFSET<<2 (0xFFC), SIZE<<16      */
#define NBIO_SDMA1_DOORBELL_RANGE 0x01D1u

/* NBIO 7.7.0 (Phoenix / Hawk Point) indirect RSMU port for CSDMA doorbell range */
#define NBIO77_RSMU_INDEX     0x0000u   /* HWID_NBIF base[1]                */
#define NBIO77_RSMU_DATA      0x0001u   /* HWID_NBIF base[1]                */
#define NBIO77_CSDMA_DB_RANGE 0x4F0AFBu /* HWID_NBIF base[3] via RSMU port  */
#define NBIO77_BIF_FB_EN      0x0100u   /* HWID_NBIF base[2]                */

/* HDP 5.0 offsets (relative to HWID_HDP base[0] = 0x0f20) */
#define HDP_READ_CACHE_INVALIDATE 0x00D1u /* write 1 to invalidate HDP rdcache */

/* MP0 (PSP 11.0.7) & MP1 (SMU 11.0.7) offsets (relative to HWID_MP0/MP1 base[0] = 0x16000) */
#define MP0_C2PMSG_33    0x0061u
#define MP0_C2PMSG_35    0x0063u    /* BL cmd/status (bit 31 = ready)   */
#define MP0_C2PMSG_36    0x0064u    /* BL fw_pri_mc_addr >> 20          */
#define MP0_C2PMSG_64    0x0080u    /* SOS ring ctrl (bit 31 = ready)   */
#define MP0_C2PMSG_67    0x0083u    /* KM ring wptr (dwords)            */
#define MP0_C2PMSG_68    0x0084u    /* KM ring rptr (dwords)            */
#define MP0_C2PMSG_69    0x0085u    /* KM ring mc_addr lo               */
#define MP0_C2PMSG_70    0x0086u    /* KM ring mc_addr hi               */
#define MP0_C2PMSG_71    0x0087u    /* KM ring size (bytes)             */
#define MP0_C2PMSG_81    0x0091u    /* SOS sign-of-life (non-zero = up) */
#define PSP_C2PMSG_READY (1u << 31) /* BL / SOS mailbox ready bit       */
#define MP1_C2PMSG_66    0x0282u    /* SMU msg (driver mailbox)         */
#define MP1_C2PMSG_67    0x0283u    /* SMU msg (VBIOS/display mailbox)  */
#define MP1_C2PMSG_82    0x0292u    /* SMU arg (driver mailbox)         */
#define MP1_C2PMSG_83    0x0293u    /* SMU arg (VBIOS/display mailbox)  */
#define MP1_C2PMSG_90    0x029Au    /* SMU resp (driver mailbox)        */
#define MP1_C2PMSG_91    0x029Bu    /* SMU resp (VBIOS/display mailbox) */

/* SMU 13.0.4 (Phoenix / Hawk Point) MP1 mailbox messages (smu_v13_0_4_ppsmc.h) */
#define SMU13_MSG_TEST             0x01u
#define SMU13_MSG_GET_VERSION      0x02u
#define SMU13_MSG_ENABLE_GFX_IMU   0x16u /* arg: 1 = ENABLE_IMU_ARG_GFXOFF_ENABLE */
#define SMU13_MSG_ALLOW_GFXOFF     0x19u
#define SMU13_MSG_DISALLOW_GFXOFF  0x1Au
#define SMU13_ENABLE_IMU_GFXOFF_EN 1u

/* GC 10.3.0 / GFXHUB 2.1 offsets (base[0] = 0x1260, base[1] = 0xa000) */
#define GC_BASE__INST0_SEG0       0x00001260u
#define GC_BASE__INST0_SEG1       0x0000A000u
#define AMDGPU_NUM_VMID           16u
#define GC_GRBM_CNTL              0x0DA0u /* base[0] */
#define GC_GRBM_STATUS2           0x0DA2u /* base[0] */
#define GRBM_STATUS2_SDMA_BUSY    (1u << 21)
#define GRBM_STATUS2_CPC_BUSY     (1u << 29) /* MEC compute command processor busy */
#define GRBM_STATUS2_CPG_BUSY     (1u << 30) /* GFX graphics command processor busy */
#define GC_GRBM_STATUS            0x0DA4u    /* base[0] */
#define GC_GRBM_SOFT_RESET        0x0DA8u    /* base[0], bit 23 = SOFT_RESET_SDMA0 */
#define GRBM_SOFT_RESET_SDMA0     (1u << 23)
#define GC_GRBM_GFX_CNTL          0x0DC2u /* base[0] */
#define GC_CP_STALLED_STAT3       0x0F3Cu /* base[0] */
#define GC_CP_STALLED_STAT1       0x0F3Du /* base[0] */
#define GC_CP_STALLED_STAT2       0x0F3Eu /* base[0] */
#define GC_CP_BUSY_STAT           0x0F3Fu /* base[0] */
#define GC_CP_STAT                0x0F40u /* base[0] */
#define GC_CP_ME_HEADER_DUMP      0x0F41u /* base[0] */
#define GC_CP_PFP_HEADER_DUMP     0x0F42u /* base[0] */
#define GC_CP_CE_HEADER_DUMP      0x0F44u /* base[0] */
#define GC_CP_PFP_UCODE_PC        0x0F45u /* base[0] */
#define GC_CP_ME_UCODE_PC         0x0F46u /* base[0] */
#define GC_CP_CE_UCODE_PC         0x0F47u /* base[0] */
#define GC_CP_MEC_CNTL            0x0F55u /* base[0] (Sienna Cichlid) */
#define CP_MEC_CNTL_ME1_HALT      (1u << 28)
#define CP_MEC_CNTL_ME2_HALT      (1u << 30)
#define CP_MEC_CNTL_ALL_HALT      (CP_MEC_CNTL_ME1_HALT | CP_MEC_CNTL_ME2_HALT)
#define GC_CP_ME_CNTL             0x0F56u /* base[0] (PFP/ME/CE halt) */
#define CP_ME_CNTL_CE_HALT        (1u << 24)
#define CP_ME_CNTL_PFP_HALT       (1u << 26)
#define CP_ME_CNTL_ME_HALT        (1u << 28)
#define CP_ME_CNTL_ALL_HALT       (CP_ME_CNTL_CE_HALT | CP_ME_CNTL_PFP_HALT | CP_ME_CNTL_ME_HALT)
#define CP_ME_CNTL_GFX11_HALT     (CP_ME_CNTL_PFP_HALT | CP_ME_CNTL_ME_HALT)
#define CP_ME_CNTL_PFP_PIPE_RESET ((1u << 18) | (1u << 19))
#define CP_ME_CNTL_ME_PIPE_RESET  ((1u << 20) | (1u << 21))

/* GC 11.0.1 / 11.0.4 (Phoenix / Hawk Point, RDNA 3) moved/RS64 register offsets */
#define GC11_CP_MEC_CNTL           0x0802u /* base[1] */
#define GC11_CP_ME_CNTL            0x0803u /* base[1] */
#define GC11_GRBM_GFX_CNTL         0x0900u /* base[1] */
#define GC11_RLC_SPM_MC_CNTL       0x0982u /* base[1] */
#define GC11_RLC_CSIB_ADDR_LO      0x0987u /* base[1] */
#define GC11_RLC_CSIB_ADDR_HI      0x0988u /* base[1] */
#define GC11_RLC_CSIB_LENGTH       0x0989u /* base[1] */
#define GC11_RLC_CP_SCHEDULERS     0x098Au /* base[1] */
#define GC11_SH_MEM_BASES          0x09E3u /* base[1] */
#define GC11_SH_MEM_CONFIG         0x09E4u /* base[1] */
#define GC11_CP_PFP_PRGRM_START    0x1E44u /* base[0] */
#define GC11_CP_ME_PRGRM_START     0x1E45u /* base[0] */
#define GC11_CP_PFP_PRGRM_START_HI 0x1E59u /* base[0] */
#define GC11_CP_ME_PRGRM_START_HI  0x1E79u /* base[0] */
#define GC11_CP_MEC_RS64_START     0x2900u /* base[1] */
#define GC11_CP_MEC_ISA_CNTL       0x2903u /* base[1] (bit 0 = ISA_MODE: 1=RS64, 0=F32) */
#define GC11_CP_MEC_RS64_CNTL      0x2904u /* base[1] */
#define GC11_CP_MEC_RS64_START_HI  0x2938u /* base[1] */
#define GC11_RLC_BOOTLOAD_11_0_1   0x4E7Eu /* base[1] (GC 11.0.1 / 11.0.4) */
#define GC11_RLC_BOOTLOAD_11_0_0   0x4E82u /* base[1] (GC 11.0.0)          */
#define GC11_SDMA0_F32_CNTL        0x589Au /* base[1] */
#define GC11_USER_SHADER_ARRAY_CFG 0x5B90u /* base[1] */
#define GC11_USER_RB_BACKEND_DIS   0x5B94u /* base[1] */

/* GC 11.0 CP_MEC_RS64_CNTL bit fields (gc_11_0_0_sh_mask.h) */
#define CP_MEC_RS64_INV_ICACHE   (1u << 4)
#define CP_MEC_RS64_PIPES_RESET  (0xFu << 16)
#define CP_MEC_RS64_PIPES_ACTIVE (0xFu << 26)
#define CP_MEC_RS64_HALT         (1u << 30)

/* GFXHUB 3.0.3 (Phoenix / GC 11.0.1 & 11.0.4) GCVM offsets (base[0]) */
#define GC11_MC_VM_FB_OFFSET        0x15A7u
#define GC11_MC_VM_SYS_APER_DEF_LSB 0x15A8u
#define GC11_MC_VM_SYS_APER_DEF_MSB 0x15A9u
#define GC11_VM_L2_CNTL5            0x15DAu
#define GC11_MC_VM_FB_LOC_BASE      0x1678u
#define GC11_MC_VM_FB_LOC_TOP       0x1679u
#define GC11_MC_VM_AGP_TOP          0x167Au
#define GC11_MC_VM_AGP_BOT          0x167Bu
#define GC11_MC_VM_AGP_BASE         0x167Cu
#define GC11_MC_VM_SYS_APER_LO      0x167Du
#define GC11_MC_VM_SYS_APER_HI      0x167Eu
#define GC11_MC_VM_L1_TLB_CNTL      0x167Fu
#define GC11_VM_CONTEXT0_CNTL       0x1688u
#define GC11_VM_INV_ENG0_REQ        0x16ABu
#define GC11_VM_INV_ENG0_ACK        0x16BDu
#define GC11_VM_INV_ENG0_RANGE_LO32 0x16CFu
#define GC11_VM_INV_ENG0_RANGE_HI32 0x16D0u
#define GC11_VM_CTX0_PTB_LO32       0x16F3u
#define GC11_VM_CTX0_PTB_HI32       0x16F4u
#define GC11_VM_CTX0_START_LO32     0x1713u
#define GC11_VM_CTX0_START_HI32     0x1714u
#define GC11_VM_CTX0_END_LO32       0x1733u
#define GC11_VM_CTX0_END_HI32       0x1734u

/* SDMA 6.0 moved UTCL1 registers (base[0]) and RB_CNTL bits (gc_11_0_0_offset.h) */
#define GC11_SDMA0_UTCL1_PAGE      0x003Fu /* base[0] (was 0x0048 on SDMA 5.2) */
#define GC11_SDMA0_UTCL1_RD_STAT   0x0040u /* base[0] (was 0x003E on SDMA 5.2) */
#define GC11_SDMA0_UTCL1_WR_STAT   0x0041u /* base[0] (was 0x003F on SDMA 5.2) */
#define SDMA6_RB_F32_WPTR_POLL_EN  (1u << 11)
#define SDMA6_RB_PRIV              (1u << 23)
#define GC_CP_RB0_RPTR             0x0F60u    /* base[0] */
#define GC_CP_RB_WPTR_DELAY        0x0F61u    /* base[0] */
#define GC_CP_RB_WPTR_POLL_CNTL    0x0F62u    /* base[0] */
#define GC_CC_GC_SHADER_ARRAY_CFG  0x100Fu    /* base[0] */
#define GC_USER_SHADER_ARRAY_CFG   0x1010u    /* base[0] */
#define GC_PA_SC_ENHANCE_3         0x1085u    /* base[0] */
#define GC_SH_MEM_BASES            0x10AAu    /* base[0] */
#define GC_SH_MEM_CONFIG           0x10ADu    /* base[0] */
#define GC_CC_RB_BACKEND_DISABLE   0x13DDu    /* base[0] */
#define GC_GB_ADDR_CONFIG          0x13DEu    /* base[0] */
#define GC_USER_RB_BACKEND_DISABLE 0x147Fu    /* base[0] */
#define GC_PA_SC_TILE_STEER_OV     0x00D7u    /* base[1] */
#define GC_CP_IB1_BASE_LO          0x20CCu    /* base[1] */
#define GC_CP_IB1_BASE_HI          0x20CDu    /* base[1] */
#define GC_CP_IB1_BUFSZ            0x20CEu    /* base[1] */
#define GC_GRBM_GFX_INDEX          0x2200u    /* base[1] */
#define GC_RLC_CP_SCHEDULERS       0x4CA1u    /* base[1] (KIQ me/pipe/q + enable) */
#define GC_RLC_CSIB_ADDR_LO        0x4CA2u    /* base[1] */
#define GC_RLC_CSIB_ADDR_HI        0x4CA3u    /* base[1] */
#define GC_RLC_CSIB_LENGTH         0x4CA4u    /* base[1] */
#define GC_GRBM_CAM_INDEX          0x5A04u    /* base[1] */
#define GC_GRBM_CAM_DATA           0x5A05u    /* base[1] */
#define GC_GRBM_CAM_DATA_UPPER     0x5A06u    /* base[1] */
#define GC_CP_GFX_ERROR            0x1DDBu    /* base[0] */
#define GC_CP_RB0_BASE             0x1DE0u    /* base[0] */
#define GC_CP_RB0_CNTL             0x1DE1u    /* base[0] */
#define GC_CP_RB0_RPTR_ADDR        0x1DE3u    /* base[0] */
#define GC_CP_RB0_RPTR_ADDR_HI     0x1DE4u    /* base[0] */
#define GC_CP_DEVICE_ID            0x1DEBu    /* base[0] */
#define GC_CP_FATAL_ERROR          0x1DF0u    /* base[0] */
#define GC_CP_RB_VMID              0x1DF1u    /* base[0] */
#define GC_CP_RB0_WPTR             0x1DF4u    /* base[0] */
#define GC_CP_RB0_WPTR_HI          0x1DF5u    /* base[0] */
#define GC_CP_RB_DB_RANGE_LO       0x1DFAu    /* base[0] */
#define GC_CP_RB_DB_RANGE_HI       0x1DFBu    /* base[0] */
#define GC_CP_MEC_DB_RANGE_LO      0x1DFCu    /* base[0] */
#define GC_CP_MEC_DB_RANGE_HI      0x1DFDu    /* base[0] */
#define GC_CPG_UTCL1_ERROR         0x1DFEu    /* base[0] */
#define GC_CP_DEBUG                0x1E1Fu    /* base[0] */
#define CP_DEBUG_UTCL1_HALT_DIS    (1u << 15) /* CPG_UTCL1_ERROR_HALT_DISABLE */
#define GC_CP_PQ_WPTR_POLL_CNTL    0x1E23u    /* base[0] */
#define GC_CP_MAX_CONTEXT          0x1E4Eu    /* base[0] */
#define GC_CP_RB0_BASE_HI          0x1E51u    /* base[0] */
#define GC_CP_PQ_STATUS            0x1E58u    /* base[0] */
#define GC_CP_GFX_MQD_BASE_ADDR    0x1E7Eu    /* base[0] */
#define GC_CP_GFX_MQD_BASE_ADDR_HI 0x1E7Fu    /* base[0] */
#define GC_CP_GFX_HQD_ACTIVE       0x1E80u    /* base[0] */
#define GC_CP_GFX_HQD_VMID         0x1E81u    /* base[0] */
#define GC_CP_GFX_HQD_PRIORITY     0x1E84u    /* base[0] */
#define GC_CP_GFX_HQD_QUANTUM      0x1E85u    /* base[0] */
#define GC_CP_GFX_HQD_BASE         0x1E86u    /* base[0] */
#define GC_CP_GFX_HQD_BASE_HI      0x1E87u    /* base[0] */
#define GC_CP_GFX_HQD_RPTR         0x1E88u    /* base[0] */
#define GC_CP_RB_WPTR_POLL_ADDR_LO 0x1E8Bu    /* base[0] */
#define GC_CP_RB_WPTR_POLL_ADDR_HI 0x1E8Cu    /* base[0] */
#define GC_CP_RB_DOORBELL_CNTL     0x1E8Du    /* base[0] */
#define GC_CP_GFX_HQD_CNTL         0x1E8Fu    /* base[0] */
#define GC_CP_GFX_HQD_WPTR         0x1E91u    /* base[0] */
#define GC_CP_GFX_MQD_CONTROL      0x1E9Au    /* base[0] */
#define GC_CP_RB_ACTIVE            0x1F40u    /* base[0] */
#define GC_CP_UTCL1_STATUS         0x1F54u    /* base[0] */
#define GC_CP_MQD_BASE_LO          0x1FA9u    /* base[0] */
#define GC_CP_MQD_BASE_HI          0x1FAAu    /* base[0] */
#define GC_CP_HQD_ACTIVE           0x1FABu    /* base[0] */
#define GC_CP_HQD_VMID             0x1FACu    /* base[0] */
#define GC_CP_HQD_PERSISTENT_STATE 0x1FADu    /* base[0] */
#define GC_CP_HQD_PQ_BASE_LO       0x1FB1u    /* base[0] */
#define GC_CP_HQD_PQ_BASE_HI       0x1FB2u    /* base[0] */
#define GC_CP_HQD_PQ_RPTR          0x1FB3u    /* base[0] */
#define GC_CP_HQD_PQ_RPTR_ADDR_LO  0x1FB4u    /* base[0] */
#define GC_CP_HQD_PQ_RPTR_ADDR_HI  0x1FB5u    /* base[0] */
#define GC_CP_HQD_PQ_WPTR_POLL_LO  0x1FB6u    /* base[0] */
#define GC_CP_HQD_PQ_WPTR_POLL_HI  0x1FB7u    /* base[0] */
#define GC_CP_HQD_PQ_DOORBELL_CNTL 0x1FB8u    /* base[0] */
#define GC_CP_HQD_PQ_CONTROL       0x1FBAu    /* base[0] */
#define GC_CP_HQD_IB_CONTROL       0x1FBEu    /* base[0] */
#define GC_CP_HQD_DEQUEUE_REQ      0x1FC1u    /* base[0] */
#define GC_CP_MQD_CONTROL          0x1FCBu    /* base[0] */
#define GC_CP_HQD_EOP_BASE_LO      0x1FCEu    /* base[0] */
#define GC_CP_HQD_EOP_BASE_HI      0x1FCFu    /* base[0] */
#define GC_CP_HQD_EOP_CONTROL      0x1FD0u    /* base[0] */
#define GC_CP_HQD_PQ_WPTR_LO       0x1FDFu    /* base[0] */
#define GC_CP_HQD_PQ_WPTR_HI       0x1FE0u    /* base[0] */
#define GC_RLC_CNTL                0x4C00u    /* base[1] */
#define GC_RLC_STAT                0x4C04u    /* base[1] */
#define GC_RLC_PG_CNTL             0x4C43u    /* base[1] (bit23=1 disables GFXOFF) */
#define RLC_PG_CNTL_GFXOFF_DISABLE (1u << 23)
#define GC_RLC_SPM_MC_CNTL         0x4C71u /* base[1] (bits[3:0]=RLC_SPM_VMID) */
#define GC_RLC_SRM_CNTL            0x4C80u /* base[1] (bit0=AUTO_INCR, bit1=SRM_ENABLE) */
#define RLC_SRM_CNTL_ENABLE        3u
#define GC_RLC_BOOTLOAD_STATUS     0x4E8Du /* base[1] (bit31=BOOTLOAD_COMPLETE) */
#define RLC_BOOTLOAD_COMPLETE      (1u << 31)
#define GC_CP_PFP_IC_BASE_LO       0x5840u /* base[1] */
#define GC_CP_PFP_IC_BASE_HI       0x5841u /* base[1] */

#define GC_VM_L2_CNTL              0x15BCu     /* base[0] */
#define GC_VM_L2_CNTL2             0x15BDu     /* base[0] */
#define GC_VM_L2_CNTL3             0x15BEu     /* base[0] */
#define GC_VM_L2_CNTL4             0x15D4u     /* base[0] */
#define GC_VM_L2_CNTL5             0x15DCu     /* base[0] */
#define GC_VM_L2_FAULT_CNTL        0x15C4u     /* base[0] */
#define GCVM_FAULT_CNTL_CLEAR      (1u << 0)   /* CLEAR_PROTECTION_FAULT_STATUS_ADDR */
#define GCVM_FAULT_CNTL_DEFAULT_EN 0x00001FFDu /* bits[12:2]=*_ENABLE_DEFAULT, bit0=CLEAR */
#define GC_VM_L2_FAULT_CNTL2       0x15C5u     /* base[0] */
#define GC_VM_L2_FAULT_STATUS      0x15C8u     /* base[0] */
#define GCVM_L2_PROTECTION_FAULT_STATUS__VMID__SHIFT 20
#define GC_VM_L2_FAULT_ADDR_LO32                     0x15C9u /* base[0] */
#define GC_VM_L2_FAULT_ADDR_HI32                     0x15CAu /* base[0] */
#define GC_VM_L2_FAULT_DEF_LO32                      0x15CBu /* base[0] */
#define GC_VM_L2_FAULT_DEF_HI32                      0x15CCu /* base[0] */
#define GC_MC_VM_SYS_APER_DEF_LSB                    0x16E8u /* base[0] */
#define GC_MC_VM_SYS_APER_DEF_MSB                    0x16E9u /* base[0] */
#define GC_GDS_VMID0_BASE                            0x20A0u /* base[0] (+2*vmid) */
#define GC_GDS_VMID0_SIZE                            0x20A1u /* base[0] (+2*vmid) */
#define GC_GDS_GWS_VMID0                             0x20C0u /* base[0] (+vmid)   */
#define GC_GDS_OA_VMID0                              0x20D0u /* base[0] (+vmid)   */
#define GC_VM_L2_ID_APER_LO_LO32                     0x15CEu /* base[0] */
#define GC_VM_L2_ID_APER_LO_HI32                     0x15CFu /* base[0] */
#define GC_VM_L2_ID_APER_HI_LO32                     0x15D0u /* base[0] */
#define GC_VM_L2_ID_APER_HI_HI32                     0x15D1u /* base[0] */
#define GC_VM_L2_ID_PHYS_OFF_LO32                    0x15D2u /* base[0] */
#define GC_VM_L2_ID_PHYS_OFF_HI32                    0x15D3u /* base[0] */
#define GC_VM_CONTEXT0_CNTL                          0x15FCu /* base[0] */
#define GC_VM_CONTEXT1_CNTL                          0x15FDu /* base[0] */
#define GCVM_CTX_CNTL_4LEVEL      0x00555407u /* ENABLE|DEPTH=3|RETRY=0|7 fault defaults */
#define GCVM_CTX_CNTL_LOW_MASK    0x007FFFFFu /* bits 22:0 modified; preserve reset bits 24:23 */
#define GC_VM_INV_ENG0_REQ        0x161Fu     /* base[0] */
#define GC_VM_INV_ENG0_ACK        0x1631u     /* base[0] */
#define GC_VM_INV_ENG0_RANGE_LO32 0x1643u     /* base[0] */
#define GC_VM_INV_ENG0_RANGE_HI32 0x1644u     /* base[0] */
#define GC_VM_CTX0_PTB_LO32       0x1667u     /* base[0] */
#define GC_VM_CTX0_PTB_HI32       0x1668u     /* base[0] */
#define GC_VM_CTX1_PTB_LO32       0x1669u     /* base[0] */
#define GC_VM_CTX1_PTB_HI32       0x166Au     /* base[0] */
#define GC_VM_CTX0_START_LO32     0x1687u     /* base[0] */
#define GC_VM_CTX0_START_HI32     0x1688u     /* base[0] */
#define GC_VM_CTX1_START_LO32     0x1689u     /* base[0] */
#define GC_VM_CTX1_START_HI32     0x168Au     /* base[0] */
#define GC_VM_CTX0_END_LO32       0x16A7u     /* base[0] */
#define GC_VM_CTX0_END_HI32       0x16A8u     /* base[0] */
#define GC_VM_CTX1_END_LO32       0x16A9u     /* base[0] */
#define GC_VM_CTX1_END_HI32       0x16AAu     /* base[0] */
#define GC_MC_VM_FB_OFFSET        0x16E7u     /* base[0] */
#define GC_MC_VM_FB_LOC_BASE      0x16FCu     /* base[0] */
#define GC_MC_VM_FB_LOC_TOP       0x16FDu     /* base[0] */
#define GCMC_VM_FB_LOCATION_BASE__FB_BASE_MASK 0x00FFFFFFu
#define GCMC_VM_FB_LOCATION_TOP__FB_TOP_MASK   0x00FFFFFFu
#define GCMC_VM_FB_OFFSET__FB_OFFSET_MASK      0x00FFFFFFu
#define GC_MC_VM_AGP_TOP                       0x16FEu /* base[0] */
#define GC_MC_VM_AGP_BOT                       0x16FFu /* base[0] */
#define GC_MC_VM_AGP_BASE                      0x1700u /* base[0] */
#define GC_MC_VM_SYS_APER_LO                   0x1701u /* base[0] */
#define GC_MC_VM_SYS_APER_HI                   0x1702u /* base[0] */
#define GC_MC_VM_L1_TLB_CNTL                   0x1703u /* base[0] */

/* MMHUB 2.0/2.1 offsets (relative to HWID_MMHUB base[0] = 0x1a000) */
#define MMHUB_VM_L2_CNTL        0x0680u
#define MMHUB_VM_CONTEXT0_CNTL  0x06C0u
#define MMHUB_MC_VM_FB_OFFSET   0x0857u
#define MMHUB_MC_VM_FB_LOC_BASE 0x086Cu
#define MMHUB_MC_VM_FB_LOC_TOP  0x086Du

/* MMHUB 3.0.1 (Phoenix / Hawk Point) offsets (HWID_MMHUB base[1] = 0x1a000; mmhub_3_0_1_offset.h)
 */
#define MMHUB3_VM_L2_CNTL        0x0700u
#define MMHUB3_VM_CONTEXT0_CNTL  0x0740u
#define MMHUB3_MC_VM_FB_OFFSET   0x08D7u
#define MMHUB3_MC_VM_FB_LOC_BASE 0x08ECu
#define MMHUB3_MC_VM_FB_LOC_TOP  0x08EDu

/* SDMA0 5.2.0 offsets (relative to HWID_GC base[0] = 0x1260; ucode on base[1]) */
#define SDMA0_CNTL                  0x001Cu
#define SDMA0_RB_RPTR_FETCH_HI      0x0020u
#define SDMA0_SEM_WAIT_TIMER_CNTL   0x0021u
#define SDMA0_RB_RPTR_FETCH         0x0022u
#define SDMA0_STATUS_REG            0x0025u
#define SDMA0_STATUS1_REG           0x0026u
#define SDMA0_UCODE_CHECKSUM        0x0029u
#define SDMA0_F32_CNTL              0x002Au /* bit 0 = HALT */
#define SDMA0_F32_HALT              (1u << 0)
#define SDMA0_UTCL1_CNTL            0x003Cu
#define SDMA0_UTCL1_RD_STATUS       0x003Eu
#define SDMA0_UTCL1_WR_STATUS       0x003Fu
#define SDMA0_UTCL1_PAGE            0x0048u
#define SDMA0_GFX_RB_CNTL           0x0080u
#define SDMA0_RB_ENABLE             (1u << 0)
#define SDMA0_GFX_RB_BASE           0x0081u
#define SDMA0_GFX_RB_BASE_HI        0x0082u
#define SDMA0_GFX_RB_RPTR           0x0083u
#define SDMA0_GFX_RB_RPTR_HI        0x0084u
#define SDMA0_GFX_RB_WPTR           0x0085u
#define SDMA0_GFX_RB_WPTR_HI        0x0086u
#define SDMA0_GFX_RB_WPTR_POLL_CNTL 0x0087u
#define SDMA0_GFX_RB_RPTR_ADDR_HI   0x0088u
#define SDMA0_GFX_RB_RPTR_ADDR_LO   0x0089u
#define SDMA0_GFX_IB_CNTL           0x008Au
#define SDMA0_IB_ENABLE             (1u << 0)
#define SDMA0_GFX_DOORBELL          0x0092u /* bit 28 = ENABLE */
#define SDMA0_DB_ENABLE             (1u << 28)
#define SDMA0_GFX_DOORBELL_OFFSET   0x00ABu /* OFFSET << 2 */
#define SDMA0_GFX_RB_WPTR_POLL_HI   0x00B2u
#define SDMA0_GFX_RB_WPTR_POLL_LO   0x00B3u
#define SDMA0_GFX_MINOR_PTR_UPDATE  0x00B5u
#define SDMA0_UCODE_ADDR            0x5880u /* base[1] */
#define SDMA0_UCODE_DATA            0x5881u /* base[1] */

/* Navi 21 Doorbell indices (DWORD offsets in BAR2; 64-bit QWORD index << 1) */
#define AMD_DB_MEC0_IDX        0x0006u /* AMDGPU_NAVI10_DOORBELL_MEC_RING0 << 1 */
#define AMD_DB_GFX0_IDX        0x0116u /* AMDGPU_NAVI10_DOORBELL_GFX_RING0 (0x8B) << 1 */
#define AMD_DB_SDMA0_IDX       0x0200u /* AMDGPU_NAVI10_DOORBELL_sDMA_ENGINE0 << 1 */
#define AMD_DB_SDMA_RANGE_SIZE 20u

/* PSP 11.0.7 Bootloader & GPCOM/KM Ring Commands (psp_gfx_if.h / amdgpu_psp.h) */
#define PSP_BL_LOAD_SYSDRV 0x00010000u
#define PSP_BL_LOAD_SOSDRV 0x00020000u
#define PSP_BL_LOAD_KDB    0x00080000u
#define PSP_BL_LOAD_SPL    0x10000000u

#define PSP_RING_TYPE_KM        2u
#define PSP_CTRL_DESTROY_RINGS  0x00030000u /* GFX_CTRL_CMD_ID_DESTROY_RINGS */
#define PSP_GFX_CMD_BUF_VERSION 1u
#define PSP_CMD_SETUP_TMR       0x00000005u
#define PSP_CMD_LOAD_IP_FW      0x00000006u
#define PSP_CMD_LOAD_TOC        0x00000020u
#define PSP_CMD_AUTOLOAD_RLC    0x00000021u

#define PSP_FW_CP_ME             1u
#define PSP_FW_CP_PFP            2u
#define PSP_FW_CP_CE             3u
#define PSP_FW_CP_MEC            4u
#define PSP_FW_CP_MEC_ME1        5u
#define PSP_FW_CP_MEC_ME2        6u
#define PSP_FW_RLC_V             7u
#define PSP_FW_RLC_G             8u
#define PSP_FW_SDMA0             9u
#define PSP_FW_SMU               18u
#define PSP_FW_RLC_GPM_MEM       20u
#define PSP_FW_RLC_SRM_MEM       21u
#define PSP_FW_RLC_SRM_CNTL      22u
#define PSP_FW_RLC_P             25u
#define PSP_FW_RLC_IRAM          26u
#define PSP_FW_GLOBAL_TAP_DELAYS 27u
#define PSP_FW_SE0_TAP_DELAYS    28u
#define PSP_FW_SE1_TAP_DELAYS    29u
#define PSP_FW_RLC_DRAM_BOOT     48u
#define PSP_FW_DMUB              51u
#define PSP_FW_SE2_TAP_DELAYS    65u
#define PSP_FW_SE3_TAP_DELAYS    66u
#define PSP_FW_IMU_I             68u
#define PSP_FW_IMU_D             69u
#define PSP_FW_SDMA_UCODE_TH0    71u
#define PSP_FW_SDMA_UCODE_TH1    72u
#define PSP_FW_RS64_PFP          87u
#define PSP_FW_RS64_ME           88u
#define PSP_FW_RS64_MEC          89u
#define PSP_FW_RS64_PFP_P0_STACK 90u
#define PSP_FW_RS64_PFP_P1_STACK 91u
#define PSP_FW_RS64_ME_P0_STACK  92u
#define PSP_FW_RS64_ME_P1_STACK  93u
#define PSP_FW_RS64_MEC_P0_STACK 94u
#define PSP_FW_RS64_MEC_P1_STACK 95u
#define PSP_FW_RS64_MEC_P2_STACK 96u
#define PSP_FW_RS64_MEC_P3_STACK 97u

typedef struct AmdPspRbFrame {
    u32 cmd_buf_addr_lo;
    u32 cmd_buf_addr_hi;
    u32 cmd_buf_size;
    u32 fence_addr_lo;
    u32 fence_addr_hi;
    u32 fence_value;
    u32 sid_lo;
    u32 sid_hi;
    u8 vmid;
    u8 frame_type;
    u8 reserved1[2];
    u32 reserved2[7];
} AmdPspRbFrame; /* 64 bytes */

typedef struct AmdPspCmdSetupTmr {
    u32 buf_phy_addr_lo;
    u32 buf_phy_addr_hi;
    u32 buf_size;
    u32 tmr_flags; /* bit 1 = virt_phy_addr */
    u32 system_phy_addr_lo;
    u32 system_phy_addr_hi;
} AmdPspCmdSetupTmr;

typedef struct AmdPspCmdLoadIpFw {
    u32 fw_phy_addr_lo;
    u32 fw_phy_addr_hi;
    u32 fw_size;
    u32 fw_type;
} AmdPspCmdLoadIpFw;

typedef struct AmdPspCmdLoadToc {
    u32 toc_phy_addr_lo;
    u32 toc_phy_addr_hi;
    u32 toc_size;
} AmdPspCmdLoadToc;

typedef struct AmdPspResp {
    u32 status;
    u32 session_id;
    u32 fw_addr_lo;
    u32 fw_addr_hi;
    u32 tmr_size;
    u32 reserved[11];
    u32 uresp[8];
} AmdPspResp; /* 96 bytes */

typedef struct AmdPspCmdResp {
    u32 buf_size;
    u32 buf_version;
    u32 cmd_id;
    u32 resp_buf_addr_lo;
    u32 resp_buf_addr_hi;
    u32 resp_offset;
    u32 resp_buf_size;
    union {
        AmdPspCmdSetupTmr setup_tmr;
        AmdPspCmdLoadIpFw load_ip_fw;
        AmdPspCmdLoadToc load_toc;
        u8 raw[864 - 28];
    } cmd;
    AmdPspResp resp; /* +864 */
    u8 pad[1024 - 864 - sizeof(AmdPspResp)];
} AmdPspCmdResp; /* 1024 bytes */

/* ------------------------------------------- Upstream amdgpu ucode headers */
typedef struct AmdCommonFwHdr {
    u32 size_bytes;
    u32 header_size_bytes;
    u16 header_version_major;
    u16 header_version_minor;
    u16 ip_version_major;
    u16 ip_version_minor;
    u32 ucode_version;
    u32 ucode_size_bytes;
    u32 ucode_array_offset_bytes;
    u32 crc32;
} AmdCommonFwHdr;

typedef struct AmdGfxFwHdrV1 {
    AmdCommonFwHdr hdr;
    u32 ucode_feature_version;
    u32 jt_offset;
    u32 jt_size;
} AmdGfxFwHdrV1;

typedef struct AmdGfxFwHdrV2 {
    AmdCommonFwHdr hdr;
    u32 ucode_feature_version;
    u32 ucode_size_bytes;
    u32 ucode_offset_bytes;
    u32 data_size_bytes;
    u32 data_offset_bytes;
    u32 ucode_start_addr_lo;
    u32 ucode_start_addr_hi;
} AmdGfxFwHdrV2;

typedef struct AmdImuFwHdrV1 {
    AmdCommonFwHdr hdr;
    u32 imu_iram_ucode_size_bytes;
    u32 imu_iram_ucode_offset_bytes;
    u32 imu_dram_ucode_size_bytes;
    u32 imu_dram_ucode_offset_bytes;
} AmdImuFwHdrV1;

typedef struct AmdDmcubFwHdrV1 {
    AmdCommonFwHdr header;
    u32 inst_const_bytes;
    u32 bss_data_bytes;
} AmdDmcubFwHdrV1;

typedef struct AmdSdmaFwHdrV1 {
    AmdCommonFwHdr hdr;
    u32 ucode_feature_version;
} AmdSdmaFwHdrV1;

typedef struct AmdSdmaFwHdrV2 {
    AmdCommonFwHdr hdr;
    u32 ucode_feature_version;
    u32 ctx_ucode_size_bytes;
    u32 ctx_jt_offset;
    u32 ctx_jt_size;
    u32 ctl_ucode_offset;
    u32 ctl_ucode_size_bytes;
    u32 ctl_jt_offset;
    u32 ctl_jt_size;
} AmdSdmaFwHdrV2;

typedef struct AmdPspBinDesc {
    u32 fw_version;
    u32 offset_bytes; /* verified from psp_fw_legacy_bin_desc */
    u32 size_bytes;
} AmdPspBinDesc;

typedef struct AmdPspFwHdrV1 {
    AmdCommonFwHdr hdr;
    AmdPspBinDesc sos;
} AmdPspFwHdrV1;

typedef struct AmdPspFwHdrV13 {
    AmdCommonFwHdr hdr;
    AmdPspBinDesc sos;
    AmdPspBinDesc toc;
    AmdPspBinDesc kdb;
    AmdPspBinDesc spl;
    AmdPspBinDesc rl;
    AmdPspBinDesc sys_drv_aux;
    AmdPspBinDesc sos_aux;
} AmdPspFwHdrV13; /* 116 bytes */

typedef struct AmdRlcFwHdrV24 {
    AmdCommonFwHdr hdr;
    u32 ucode_feature_version;
    u32 jt_offset;
    u32 jt_size;
    u32 save_and_restore_offset;
    u32 clear_state_descriptor_offset;
    u32 avail_scratch_ram_locations;
    u32 reg_restore_list_size;
    u32 reg_list_format_start;
    u32 reg_list_format_separate_start;
    u32 starting_offsets_start;
    u32 reg_list_format_size_bytes;
    u32 reg_list_format_array_offset_bytes;
    u32 reg_list_size_bytes;
    u32 reg_list_array_offset_bytes;
    u32 reg_list_format_separate_size_bytes;
    u32 reg_list_format_separate_array_offset_bytes;
    u32 reg_list_separate_size_bytes;
    u32 reg_list_separate_array_offset_bytes;
    u32 reg_list_format_direct_reg_list_length;
    u32 save_restore_list_cntl_ucode_ver;
    u32 save_restore_list_cntl_feature_ver;
    u32 save_restore_list_cntl_size_bytes;
    u32 save_restore_list_cntl_offset_bytes;
    u32 save_restore_list_gpm_ucode_ver;
    u32 save_restore_list_gpm_feature_ver;
    u32 save_restore_list_gpm_size_bytes;
    u32 save_restore_list_gpm_offset_bytes;
    u32 save_restore_list_srm_ucode_ver;
    u32 save_restore_list_srm_feature_ver;
    u32 save_restore_list_srm_size_bytes;
    u32 save_restore_list_srm_offset_bytes;
    u32 rlc_iram_ucode_size_bytes;
    u32 rlc_iram_ucode_offset_bytes;
    u32 rlc_dram_ucode_size_bytes;
    u32 rlc_dram_ucode_offset_bytes;
    u32 rlcp_ucode_version;
    u32 rlcp_ucode_feature_version;
    u32 rlcp_ucode_size_bytes;
    u32 rlcp_ucode_offset_bytes;
    u32 rlcv_ucode_version;
    u32 rlcv_ucode_feature_version;
    u32 rlcv_ucode_size_bytes;
    u32 rlcv_ucode_offset_bytes;
    u32 global_tap_delays_ucode_size_bytes;
    u32 global_tap_delays_ucode_offset_bytes;
    u32 se0_tap_delays_ucode_size_bytes;
    u32 se0_tap_delays_ucode_offset_bytes;
    u32 se1_tap_delays_ucode_size_bytes;
    u32 se1_tap_delays_ucode_offset_bytes;
    u32 se2_tap_delays_ucode_size_bytes;
    u32 se2_tap_delays_ucode_offset_bytes;
    u32 se3_tap_delays_ucode_size_bytes;
    u32 se3_tap_delays_ucode_offset_bytes;
} AmdRlcFwHdrV24; /* 244 bytes */

/* ------------------------------------------- GPUVM & Ring structures */
typedef struct AmdGpuVm {
    u64 *pdb2_va; /* root page directory (level 0, 4 KB) */
    u64 pdb2_pa;
    u64 tables_alloc; /* count of allocated 4 KB PT/PD pages */
} AmdGpuVm;

typedef struct AmdRing {
    u32 *cpu;     /* kernel VA of DMA ring buffer        */
    u64 phys;     /* physical address of ring buffer     */
    u32 dw_count; /* power-of-2 ring size in dwords      */
    u32 dw_mask;  /* dw_count - 1                        */
    u64 wptr;     /* monotonic write pointer (dwords)    */
    u64 rptr;     /* monotonic read pointer (dwords)     */
} AmdRing;

typedef struct AmdGpuInfo {
    int present;
    int is_navi21;
    int is_phoenix;
    int is_supported;
    u8 gc_major, gc_minor, gc_rev;
    PciDev pci;
    const char *name;
    u64 vram_bar, vram_size;         /* BAR0 (256 MB, 512 MB+ APU, or ReBAR) */
    u64 doorbell_bar, doorbell_size; /* BAR2                                */
    u64 mmio_bar, mmio_size;         /* BAR5                                */
    u32 pcie_gen, pcie_width;
    int has_rebar;
    u32 rebar_sup_mask, rebar_cur_mb;
    int has_msix, has_msi;
} AmdGpuInfo;

/* ------------------------------------------- IP Discovery (discovery.h) */
#define AMD_DISC_BIN_SIG 0x28211407u
#define AMD_DISC_IP_SIG  0x53445049u /* "IPDS" */
#define AMD_DISC_MAX_IPS 64

/* Standard AMD HWID values (Linux 6.12 soc15_hw_ip.h) */
#define HWID_MP1    1u  /* SMU / PMFW                        */
#define HWID_THM    3u  /* Thermal                           */
#define HWID_GC     11u /* Graphics & Compute (GFX10.3/RLC)  */
#define HWID_VCN    12u /* Video Core Next (UVD_HWID)        */
#define HWID_DF     30u /* Data Fabric                       */
#define HWID_UMC    32u /* Unified Memory Controller         */
#define HWID_MMHUB  34u /* Multi-Media Hub                   */
#define HWID_ATHUB  35u /* Address Translation Hub           */
#define HWID_OSSSYS 40u /* Interrupt Handler (IH)            */
#define HWID_HDP    41u /* Host Data Path                    */
#define HWID_SDMA0  42u
#define HWID_SDMA1  43u
#define HWID_SMUIO  45u
#define HWID_CLK    53u
#define HWID_FUSE   56u
#define HWID_SDMA2  68u
#define HWID_SDMA3  69u
#define HWID_NBIF   108u /* NBIO / PCIe                       */
#define HWID_MP0    255u /* PSP Secure Processor              */
#define HWID_DMU    271u /* Display Core Next (DCN 3.0)       */

/* DCN 3.0 (Sienna Cichlid) HUBP/HUBPREQ/OTG register dword offsets
 * (HWID_DMU, segment base[2] = 0x34C0; verified against Linux 6.12 dcn_3_0_0_offset.h). */
#define DCN3_NUM_PIPES                       6u
#define DCN3_VTG_CONTROL(otg)                (0x0528u + (u32)(otg))
#define DCN314_VTG_CONTROL(otg)              (0x052Du + (u32)(otg))
#define DCN3_HUBP_STRIDE                     0x00DCu
#define DCN3_HUBP_VIEWPORT_START(pipe)       (0x05E9u + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBP_VIEWPORT_DIM(pipe)         (0x05EAu + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBP_CNTL(pipe)                 (0x05F3u + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_SURFACE_PITCH(pipe)     (0x0607u + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_PRI_ADDR_LO(pipe)       (0x060Au + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_PRI_ADDR_HI(pipe)       (0x060Bu + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_FLIP_CNTL(pipe)         (0x061Bu + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_EARLIEST_LO(pipe)       (0x0625u + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_EARLIEST_HI(pipe)       (0x0626u + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_BLANK_OFFSET_0(pipe)    (0x0644u + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_BLANK_OFFSET_1(pipe)    (0x0645u + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_DST_DIMENSIONS(pipe)    (0x0646u + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_PER_LINE_DELIVERY(pipe) (0x065Bu + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_HUBPREQ_REF_FREQ_TO_PIX(pipe)   (0x065Du + (u32)(pipe) * DCN3_HUBP_STRIDE)
#define DCN3_DSCL_STRIDE                     0x016Bu
#define DCN3_DSCL_MODE(pipe)                 (0x0CFBu + (u32)(pipe) * DCN3_DSCL_STRIDE)
#define DCN3_DSCL_RECOUT_START(pipe)         (0x0D11u + (u32)(pipe) * DCN3_DSCL_STRIDE)
#define DCN3_DSCL_RECOUT_SIZE(pipe)          (0x0D12u + (u32)(pipe) * DCN3_DSCL_STRIDE)
#define DCN3_DSCL_MPC_SIZE(pipe)             (0x0D13u + (u32)(pipe) * DCN3_DSCL_STRIDE)
#define DCN3_OTG_STRIDE                      0x0080u
#define DCN3_OTG_H_TOTAL(otg)                (0x1B2Au + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_H_BLANK(otg)                (0x1B2Bu + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_H_SYNC_A(otg)               (0x1B2Cu + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_H_SYNC_A_CNTL(otg)          (0x1B2Du + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_H_TIMING_CNTL(otg)          (0x1B2Eu + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_V_TOTAL(otg)                (0x1B2Fu + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_V_TOTAL_MIN(otg)            (0x1B30u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_V_TOTAL_MAX(otg)            (0x1B31u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_V_TOTAL_CONTROL(otg)        (0x1B33u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_V_BLANK(otg)                (0x1B36u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_V_SYNC_A(otg)               (0x1B37u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_V_SYNC_A_CNTL(otg)          (0x1B38u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_CONTROL(otg)                (0x1B41u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_STATUS(otg)                 (0x1B49u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_STATUS_POS(otg)             (0x1B4Au + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_FRAME_COUNT(otg)            (0x1B4Cu + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_DB_CONTROL(otg)             (0x1B5Bu + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_CLOCK_CTRL(otg)             (0x1B86u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN314_OTG_CLOCK_CTRL(otg)           (0x1B85u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_VSTARTUP_PARAM(otg)         (0x1B87u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_VUPDATE_PARAM(otg)          (0x1B88u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_VREADY_PARAM(otg)           (0x1B89u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_MASTER_LOCK(otg)            (0x1B8Bu + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN314_OTG_VSTARTUP_PARAM(otg)       (0x1B86u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN314_OTG_VUPDATE_PARAM(otg)        (0x1B87u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN314_OTG_VREADY_PARAM(otg)         (0x1B88u + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN314_OTG_MASTER_LOCK(otg)          (0x1B8Au + (u32)(otg) * DCN3_OTG_STRIDE)
#define DCN3_OTG_GLOBAL_CTRL0(otg)           (0x1B90u + (u32)(otg) * DCN3_OTG_STRIDE)

/* DCN 3.0 / 3.1.4 DCCG clock/DTO registers (HWID_DMU, base[1] = 0xC0) */
#define DCN314_PHYPLL_RESYNC_CNTL(i)  (0x0040u + (u32)(i))
#define DCN3_DENTIST_DISPCLK_CNTL     0x0064u
#define DCN314_OTG_PIXEL_RATE_DIV     0x006Fu
#define DCN314_MICROSECOND_TIME_BASE  0x007Bu
#define DCN3_OTG_PIXEL_RATE_CNTL(otg) (0x0080u + (u32)(otg) * 4u)
#define DCN3_DP_DTO_PHASE(otg)        (0x0081u + (u32)(otg) * 4u)
#define DCN3_DP_DTO_MODULO(otg)       (0x0082u + (u32)(otg) * 4u)
#define DCN3_DPPCLK0_DTO_PARAM        0x0099u
#define DCN3_DCCG_AUDIO_DTO_SOURCE    0x00ABu
#define DCN3_DCCG_AUDIO_DTO0_PHASE    0x00ACu
#define DCN3_DCCG_AUDIO_DTO0_MODULE   0x00ADu
#define DCN3_DPPCLK_DTO_CTRL          0x00B6u

/* DCN 3.0 / 3.1.4 PHY SYMCLK, Azalia, DP AUX, AFMT, DIG, HDMI, and DP stream registers (HWID_DMU,
 * base[2] = 0x34C0) */
#define DCN3_PHYSYMCLK_CNTL(i)           (0x0052u + (u32)(i))
#define DCN3_AZ_ENDPOINT_INDEX(i)        (0x0386u + (u32)(i) * 6u)
#define DCN3_AZ_ENDPOINT_DATA(i)         (0x0387u + (u32)(i) * 6u)
#define DCN3_AZ_IX_CHANNEL_SPEAKER       0x0025u
#define DCN3_AZ_IX_AUDIO_DESC0           0x0028u
#define DCN3_AZ_IX_SINK_INFO0            0x003Au
#define DCN3_AZ_IX_SINK_INFO1            0x003Bu
#define DCN3_AZ_IX_SINK_INFO4            0x003Eu
#define DCN3_AZ_IX_HOT_PLUG_CONTROL      0x0054u
#define DCN3_AUX_STRIDE                  0x001Cu
#define DCN3_AUX_CONTROL(i)              (0x1F50u + (u32)(i) * DCN3_AUX_STRIDE)
#define DCN3_AUX_SW_CONTROL(i)           (0x1F51u + (u32)(i) * DCN3_AUX_STRIDE)
#define DCN3_AUX_ARB_CONTROL(i)          (0x1F52u + (u32)(i) * DCN3_AUX_STRIDE)
#define DCN3_AUX_INT_CONTROL(i)          (0x1F53u + (u32)(i) * DCN3_AUX_STRIDE)
#define DCN3_AUX_SW_STATUS(i)            (0x1F54u + (u32)(i) * DCN3_AUX_STRIDE)
#define DCN3_AUX_SW_DATA(i)              (0x1F56u + (u32)(i) * DCN3_AUX_STRIDE)
/* DCN 3.1.4 DMCUB & DC_I2C registers (HWID_DMU, base[2] = 0x34C0; Linux dcn_3_1_4_offset.h) */
#define DCN314_DMCUB_REGION5_OFFSET      0x0198u
#define DCN314_DMCUB_REGION5_OFFSET_HI   0x0199u
#define DCN314_DMCUB_REGION5_TOP_ADDR    0x01A2u
#define DCN314_DMCUB_CW_BASE(index)      (0x01A5u + (u32)(index))
#define DCN314_DMCUB_CW_TOP(index)       (0x01ADu + (u32)(index))
#define DCN314_DMCUB_CW_OFFSET(index)    (0x01B5u + (u32)(index) * 2u)
#define DCN314_DMCUB_CW_OFFSET_HI(index) (0x01B6u + (u32)(index) * 2u)
#define DCN314_DMCUB_INST_FETCH_FAULT    0x01CCu
#define DCN314_DMCUB_DATA_WRITE_FAULT    0x01CDu
#define DCN314_DMCUB_INBOX1_BASE_ADDR    0x01D4u
#define DCN314_DMCUB_INBOX1_SIZE         0x01D5u
#define DCN314_DMCUB_INBOX1_WPTR         0x01D6u
#define DCN314_DMCUB_INBOX1_RPTR         0x01D7u
#define DCN314_DMCUB_OUTBOX0_BASE_ADDR   0x01D8u
#define DCN314_DMCUB_OUTBOX0_SIZE        0x01D9u
#define DCN314_DMCUB_OUTBOX0_WPTR        0x01DAu
#define DCN314_DMCUB_OUTBOX0_RPTR        0x01DBu
#define DCN314_DMCUB_OUTBOX1_BASE_ADDR   0x01DCu
#define DCN314_DMCUB_OUTBOX1_SIZE        0x01DDu
#define DCN314_DMCUB_OUTBOX1_WPTR        0x01DEu
#define DCN314_DMCUB_OUTBOX1_RPTR        0x01DFu
#define DCN314_DMCUB_SCRATCH0            0x01E3u
#define DCN314_DMCUB_SCRATCH7            0x01EAu
#define DCN314_DMCUB_SCRATCH14           0x01F1u
#define DCN314_DMCUB_SCRATCH15           0x01F2u
#define DCN314_DMCUB_CNTL                0x01F6u
#define DCN314_DMCUB_GPINT_DATAIN1       0x01F8u
#define DCN314_DMCUB_UNDEF_ADDR_FAULT    0x01FAu
#define DCN314_DMCUB_CNTL2               0x0200u
#define DCN314_MMHUBBUB_SOFT_RESET       0x0342u

#define DCN314_DC_I2C_CONTROL                 0x1E98u
#define DCN314_DC_I2C_ARBITRATION             0x1E99u
#define DCN314_DC_I2C_SW_STATUS               0x1E9Bu
#define DCN314_DC_I2C_DDC_HW_STATUS(ddc_line) (0x1E9Cu + (u32)(ddc_line))
#define DCN314_DC_I2C_DDC_SPEED(ddc_line)     (0x1EA2u + (u32)(ddc_line) * 2u)
#define DCN314_DC_I2C_DDC_SETUP(ddc_line)     (0x1EA3u + (u32)(ddc_line) * 2u)
#define DCN314_DC_I2C_TRANSACTION(index)      (0x1EAEu + (u32)(index))
#define DCN314_DC_I2C_DATA                    0x1EB2u
#define DCN314_DIO_LINK_CNTL(i)               (0x1F04u + (u32)(i))

#define DCN3_DIG_STRIDE                 0x0100u
#define DCN3_VPG_GENERIC_ACCESS_CTRL(i) (0x2068u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_VPG_GENERIC_PACKET_DATA(i) (0x2069u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_VPG_GSP_IMMED_UPDATE(i)    (0x206Bu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_VPG_GENERIC_STATUS(i)      (0x206Cu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_VPG_MEM_PWR(i)             (0x206Du + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_AUDIO_PKT_CTL2(i)     (0x2075u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_60958_0(i)            (0x2078u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_60958_1(i)            (0x2079u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_60958_2(i)            (0x207Fu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_AUDIO_PKT_CTL(i)      (0x2082u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_INFOFRAME_CTL0(i)     (0x2083u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_AUDIO_SRC_CTL(i)      (0x2085u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_MEM_PWR(i)            (0x2087u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DIG_FE_CNTL(i)             (0x208Bu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DIG_CLOCK_PATTERN(i)       (0x208Eu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DIG_FIFO_STATUS(i)         (0x2091u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN314_DIG_FIFO_CTRL0(i)        (0x2091u + (u32)(i) * DCN3_DIG_STRIDE)
/* DCN 3.1.x shifts DIG0_HDMI_CONTROL..DIG0_DIG_BE_EN_CNTL by +1 vs DCN 3.0.0 (`dig_shift` = 0 or
 * 1). */
#define DCN3_HDMI_CONTROL(i, dig_shift) (0x2093u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_AUDIO_PKT_CTL(i, dig_shift) \
    (0x2095u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_ACR_PKT_CTL(i, dig_shift) \
    (0x2096u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_VBI_PKT_CTL(i, dig_shift) \
    (0x2097u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_INFOFRAME_CTL0(i, dig_shift) \
    (0x2098u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_INFOFRAME_CTL1(i, dig_shift) \
    (0x2099u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_GENERIC_PKT_CTL0(i, dig_shift) \
    (0x209Au + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_GENERIC_PKT_CTL1(i, dig_shift) \
    (0x209Eu + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_GC(i, dig_shift)        (0x209Du + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_ACR_32_0(i, dig_shift)  (0x20A7u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_ACR_32_1(i, dig_shift)  (0x20A8u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_ACR_44_0(i, dig_shift)  (0x20A9u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_ACR_44_1(i, dig_shift)  (0x20AAu + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_ACR_48_0(i, dig_shift)  (0x20ABu + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_HDMI_ACR_48_1(i, dig_shift)  (0x20ACu + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_AFMT_CNTL(i, dig_shift)      (0x20AFu + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DIG_BE_CNTL(i, dig_shift)    (0x20B0u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DIG_BE_EN_CNTL(i, dig_shift) (0x20B1u + (u32)(dig_shift) + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN314_DIG_TMDS_CTL_BITS(i)       (0x20DFu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN314_UNIPHYB_LINK_CNTL          0x286Fu
#define DCN314_RDPCSTX1_CNTL              0x2A08u
#define DCN314_RDPCSTX1_CLOCK_CNTL        0x2A09u
#define DCN314_RDPCSTX1_CNTL2             0x2A11u
#define DCN314_RDPCSTX1_PHY_CNTL0         0x2A18u
#define DCN314_RDPCSTX1_PHY_CNTL2         0x2A1Au
#define DCN314_RDPCSTX1_PHY_CNTL3         0x2A1Bu
#define DCN314_RDPCSTX1_PHY_CNTL4         0x2A1Cu
#define DCN314_RDPCSTX1_PHY_CNTL5         0x2A1Du
#define DCN314_RDPCSTX1_PHY_CNTL6         0x2A1Eu
#define DCN3_DP_LINK_CNTL(i)              (0x2108u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_PIXEL_FORMAT(i)           (0x2109u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_VID_STREAM_CNTL(i)        (0x210Cu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_STEER_FIFO(i)             (0x210Du + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_VID_TIMING(i)             (0x2110u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_VID_N(i)                  (0x2111u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_VID_M(i)                  (0x2112u + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_MSA_TIMING1(i)            (0x214Cu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_MSA_TIMING2(i)            (0x214Du + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_MSA_TIMING3(i)            (0x214Eu + (u32)(i) * DCN3_DIG_STRIDE)
#define DCN3_DP_MSA_TIMING4(i)            (0x214Fu + (u32)(i) * DCN3_DIG_STRIDE)

#pragma pack(push, 1)
typedef struct AmdDiscTableInfo {
    u16 offset;
    u16 checksum;
    u16 size;
    u16 padding;
} AmdDiscTableInfo;

typedef struct AmdDiscBinHdr {
    u32 binary_signature;
    u16 version_major;
    u16 version_minor;
    u16 binary_checksum;
    u16 binary_size;
    AmdDiscTableInfo table_list[6]; /* [0] = IP_DISCOVERY                */
} AmdDiscBinHdr;

typedef struct AmdDieInfo {
    u16 die_id;
    u16 die_offset;
} AmdDieInfo;

typedef struct AmdIpDiscHdr {
    u32 signature;
    u16 version;
    u16 size;
    u32 id;
    u16 num_dies;
    AmdDieInfo die_info[16];
    u16 padding;
} AmdIpDiscHdr;

typedef struct AmdDieHdr {
    u16 die_id;
    u16 num_ips;
} AmdDieHdr;

typedef struct AmdIpHdr {
    u16 hw_id;
    u8 instance;
    u8 num_bases;
    u8 major;
    u8 minor;
    u8 revision;
    u8 flags;
} AmdIpHdr;
#pragma pack(pop)

typedef struct AmdDiscIp {
    u16 hw_id;
    u8 die_id, instance, major, minor, revision, num_bases;
    u32 base[5]; /* dword MMIO register base offsets  */
} AmdDiscIp;

typedef struct AmdIpTable {
    u32 count;
    AmdDiscIp ips[AMD_DISC_MAX_IPS];
} AmdIpTable;

/* ------------------------------------------- VRAM Coalescing Allocator */
#define VRAM_MAX_SPANS 4096
typedef struct AmdVramSpan {
    u64 addr;
    u64 size;
} AmdVramSpan;

typedef struct AmdVramAlloc {
    u64 base;
    u64 total;
    u64 free_bytes;
    u32 nfree;
    AmdVramSpan free_list[VRAM_MAX_SPANS];
} AmdVramAlloc;

/* ------------------------------------------- Ring-3 petragpu.dll ABI
 * PetraGpuInfoAbi (120 B) and PetraGpuDispatchAbi (112 B) are defined in
 * petragpu_abi.h (included above) and shared with Ring-3 apps.
 */

#define PETRAGPU_LIST(X)       \
    X(PetraGpuGetInfo)         \
    X(PetraGpuCreateContext)   \
    X(PetraGpuDestroyContext)  \
    X(PetraGpuAllocVram)       \
    X(PetraGpuFreeVram)        \
    X(PetraGpuPinHost)         \
    X(PetraGpuUnpinHost)       \
    X(PetraGpuSubmitCopy)      \
    X(PetraGpuSubmitDispatch)  \
    X(PetraGpuSubmitBatch)     \
    X(PetraGpuWaitFence)       \
    X(PetraGpuMapFence)        \
    X(PetraGpuWriteVram)       \
    X(PetraGpuCreateIB)        \
    X(PetraGpuSubmitIB)        \
    X(PetraGpuDestroyIB)       \
    X(PetraGpuGetHwInfo)       \
    X(PetraGpuCreateVmContext) \
    X(PetraGpuAllocVramEx)     \
    X(PetraGpuMapVram)         \
    X(PetraGpuUnmapVram)       \
    X(PetraGpuVmMapVram)       \
    X(PetraGpuVmMapUser)       \
    X(PetraGpuVmUnmap)         \
    X(PetraGpuSubmitCs)        \
    X(PetraGpuQueryFault)      \
    X(PetraGpuWaitFenceEx)     \
    X(PetraGpuPresentWindow)   \
    X(PetraGpuQueryMem)

/* Read-only PCIe/MMIO probe & shell commands */
int amdgpu_probe(AmdGpuInfo *out);
int gpu_has_radv_icd(void);            /* 1 if Navi 21 present and X:\vulkan_radeon.dll exists */
int amdgpu_has_active_ctx(void);       /* 1 if any ring-3 GPU context is open or draining */
int amdgpu_has_quarantined_vmid(void); /* 1 if any VMID or DMA pin is still quarantined */
int amdgpu_hw_probe(void);             /* map BAR5, read VRAM size & IP Disc  */
const AmdDiscIp *amdgpu_find_ip(u16 hw_id, u8 instance);
int amdgpu_vram_read(u64 vram_off, void *dst, u32 bytes);
int amdgpu_vram_write(u64 vram_off, const void *src, u32 bytes);
void amdgpu_info_cmd(void);       /* shell command "gpu"                 */
void amdgpu_cmd(const char *arg); /* shell command "gpu [subcmd]"        */
void diag_cmd(void);              /* shell command "diag"                */
int amdgpu_selftest(void);        /* shell command "gputest"             */
struct Process;
void gpu_proc_exit(struct Process *p);             /* release GPU contexts on proc exit   */
int amdgpu_proc_is_quarantined(struct Process *p); /* 1 if GPU drain/unmap timed out */

/* Hardware-accelerated desktop display & GPU compositor backend (DCN 3.0 VSync flip
 * + MEC0 Wave32 compute compositor + SDMA0 window uploads).
 * Returns 0 on QEMU or non-AMD GPUs so wm.c falls back to CPU framebuffer automatically. */

int amdgpu_disp_init(u32 *back_px, u32 width, u32 height, u32 pitch, const GpuDispLuts *luts);
int amdgpu_disp_is_active(void);
u32 amdgpu_disp_hz(void);
int amdgpu_disp_get_rates(u32 *out_rates, int max_rates);
int amdgpu_disp_set_refresh(u32 target_hz);
int amdgpu_disp_revert_timing(void);
int amdgpu_disp_revert_timing_timeout(u32 timeout_ms);
int amdgpu_disp_has_baseline(void);
int amdgpu_disp_restore_pending(void);
int amdgpu_disp_set_viewport(u32 w, u32 h, const u32 *wall_px, u32 wall_pitch);
void amdgpu_disp_get_info(char *mon_out, usize mon_cap, char *link_out, usize link_cap,
                          u32 *native_w, u32 *native_h, u32 *native_hz);
void amdgpu_disp_cmd_hz_list(void);
void amdgpu_disp_cmd_mode_list(void);
int amdgpu_disp_set_mode(u32 width, u32 height, u32 hz, const u32 *wall_px, u32 wall_pitch);
u32 amdgpu_disp_pitch(void);
u32 amdgpu_disp_expected_pitch(u32 width, u32 height, u32 hz);
int amdgpu_disp_can_set_mode(u32 width, u32 height);
void amdgpu_disp_get_boot_mode(u32 *width_out, u32 *height_out, u32 *hz_out);
void amdgpu_disp_get_live_mode(u32 *width_out, u32 *height_out, u32 *hz_out);
u64 amdgpu_disp_wallpaper_mc(void);
u64 amdgpu_disp_vram_mc(u64 vram_off);
u64 amdgpu_disp_win_alloc(u64 bytes);
void amdgpu_disp_win_free(u64 vram_mc, u64 bytes);
int amdgpu_disp_win_upload(u64 dst_mc, const u32 *src_px, u32 pitch_px, u32 y0, u32 y1);
int amdgpu_disp_gfx_fence_done(u64 fence);
int amdgpu_disp_gfx_fence_wait_us(u64 fence, u32 max_us);
u64 amdgpu_disp_geom_gen(void);
void amdgpu_disp_bump_geom_gen(void);
int amdgpu_disp_compose(const GpuCompOp *ops, int nops, u64 expected_geom_gen);
int amdgpu_disp_wait_comp(u32 timeout_ms);
int amdgpu_disp_readback_front(u32 *dst_px, u64 dst_bytes);
int amdgpu_disp_readback_pending(void);
int amdgpu_disp_capture_i420(u8 *dst_contig, u32 max_bytes, u32 scale_shift, u32 *out_w,
                             u32 *out_h);
int amdgpu_disp_capture_release(void);
int amdgpu_disp_flip(void);
int amdgpu_disp_flip_pending(void);
int amdgpu_disp_wait_flip(u32 timeout_ms);
void amdgpu_disp_restore_gop(void);
void amdgpu_disp_restore_gop_sync(void);
int amdgpu_kexec_quiesce(u32 timeout_ms);
void amdgpu_disp_status(char *out, usize cap);
void amdgpu_disp_cmd_info(void);
void amdgpu_disp_cmd_edid(void);

/* Firmware & IP Discovery validation */
u32 amdgpu_crc32(const void *data, usize len);
int amdgpu_fw_parse(const void *buf, usize len, AmdCommonFwHdr *out, const u8 **payload_out);
const char *amdgpu_hwid_name(u16 hw_id);
int amdgpu_parse_ip_discovery(const void *buf, usize len, AmdIpTable *out);

/* 16 GB VRAM coalescing allocator */
void vram_init(AmdVramAlloc *a, u64 base, u64 size);
int vram_alloc(AmdVramAlloc *a, u64 size, u64 align, u64 *addr_out);
int vram_free(AmdVramAlloc *a, u64 addr, u64 size);

/* 4-level GFX10.3 GPUVM (live VMID1 + selftest/simulator) */
int gpuvm_create(AmdGpuVm *vm);
void gpuvm_destroy(AmdGpuVm *vm);
int gpuvm_map_vram(AmdGpuVm *vm, u64 gpu_va, u64 vram_pa, u64 npages, u64 flags);
int gpuvm_map_host(AmdGpuVm *vm, u64 gpu_va, u64 host_pa, u64 npages, u64 flags);
int gpuvm_map_user(AmdGpuVm *vm, u64 gpu_va, u64 *as, u64 user_va, u64 npages, u64 flags);
void gpuvm_unmap(AmdGpuVm *vm, u64 gpu_va, u64 npages);
u64 gpuvm_lookup(const AmdGpuVm *vm, u64 gpu_va);

#if AMDGPU_DIAG

/* DMA ring + SDMA 5.2 / PM4 emitters (selftest & simulator mode) */
int amdring_alloc(AmdRing *r, u32 dw_count);
void amdring_free(AmdRing *r);
void amdring_push(AmdRing *r, u32 dw);
void sdma52_emit_nop(AmdRing *r, u32 count);
void sdma52_emit_write_linear(AmdRing *r, u64 dst_va, u32 val);
void sdma52_emit_copy_linear(AmdRing *r, u64 src_va, u64 dst_va, u32 bytes);
void sdma52_emit_fence(AmdRing *r, u64 fence_va, u32 seq);
void sdma52_emit_trap(AmdRing *r, u32 ctx);
void pm4_emit_nop(AmdRing *r, u32 count);
void pm4_emit_set_sh_reg(AmdRing *r, u32 reg, const u32 *vals, u32 count);
void pm4_emit_acquire_mem(AmdRing *r, u32 gcr_cntl);
void pm4_emit_dispatch_direct(AmdRing *r, u32 gx, u32 gy, u32 gz, u32 init_val);
void pm4_emit_release_mem(AmdRing *r, u32 event_type, u64 dst_va, u64 data, int send_int);
void pm4_emit_compute_dispatch(AmdRing *r, u64 shader_va, u64 arg_va, u32 rsrc1, u32 rsrc2,
                               u32 local_x, u32 local_y, u32 local_z, u32 grid_x, u32 grid_y,
                               u32 grid_z, u64 fence_va, u64 fence_seq);
#endif /* AMDGPU_DIAG */

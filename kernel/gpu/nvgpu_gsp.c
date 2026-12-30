/* nvgpu_gsp.c -- NVIDIA GA102 r535.113.01 GSP-RM firmware boot, Falcon/SEC2
 * HS loader, VBIOS FWSEC-FRTS/SB runner, Radix-3 builder, LibOS init args,
 * cmdq/msgq RPC transport, CPU sequencer, and RM object RPC helpers.
 *
 * Cross-checked against Linux 6.12 drivers/gpu/drm/nouveau/nvkm/subdev/gsp/
 * (r535.c, ga102.c, tu102.c, fwsec.c) and nvkm/falcon/{ga102,gm200}.c.
 */
#include "nvgpu_int.h"

NvGspState g_nv_gsp;
static KMutex s_gsp_rpc_mtx;
static int s_gsp_rpc_broken;

/* GA102 Falcon / RISC-V / BROM / FBIF register bitfields */
#define NV_PRISCV_RISCV_BCR_CTRL_CORE_SELECT_RISCV   0x00000010u
#define NV_PRISCV_RISCV_BCR_CTRL_VALID_TRUE          1u
#define NV_PFALCON_FALCON_HWCFG2_RESET_READY_TRUE    0x80000000u
#define NV_PGSP_FALCON_ENGINE_RESET_TRUE             0x00000001u
#define NV_PFALCON_FALCON_HWCFG2_MEM_SCRUBBING       0x00001000u
#define NV_PRISCV_RISCV_CPUCTL_ACTIVE_STAT_ACTIVE    0x00000080u
#define NV_PFALCON_FALCON_DMATRFCMD_SIZE_SHIFT       8u
#define NV_PFALCON_FALCON_DMATRFCMD_SIZE_256B        6u
#define NV_PFALCON_FALCON_DMATRFCMD_IMEM_TRUE        0x00000010u
#define NV_PFALCON_FALCON_DMATRFCMD_SEC              0x00000004u
#define NV_PFALCON_FALCON_DMATRFCMD_IDLE_TRUE        0x00000002u
#define NV_PFALCON_FBIF_CTL_ALLOW_PHYS_NO_CTX_ALLOW  0x00000080u
#define NV_PFALCON2_FALCON_MOD_SEL_ALGO_RSA3K        0x00000001u
#define NV_PFALCON_FALCON_CPUCTL_ALIAS_EN_TRUE       0x00000040u
#define NV_PFALCON_FALCON_CPUCTL_ALIAS_STARTCPU_TRUE 0x00000002u
#define NV_PFALCON_FALCON_CPUCTL_STARTCPU_TRUE       0x00000002u
#define NV_PFALCON_FALCON_CPUCTL_HALTED_TRUE         0x00000010u

/* VBIOS BIT / PMU / FWSEC descriptor constants */
#define BIT_HEADER_SIZE_OFFSET                                        8
#define BIT_HEADER_V1_00_TOKEN_SIZE_OFF                               9
#define BIT_HEADER_V1_00_TOKEN_ENTRIES_OFF                            10
#define BIT_TOKEN_V1_00_SIZE_6                                        6u
#define BIT_TOKEN_FALCON_DATA                                         'p'
#define BIT_DATA_FALCON_DATA_V2_SIZE_4                                4u
#define FALCON_UCODE_TABLE_HDR_V1_HEADER_SIZE_OFF                     1
#define FALCON_UCODE_TABLE_HDR_V1_ENTRY_SIZE_OFF                      2
#define FALCON_UCODE_TABLE_HDR_V1_ENTRY_COUNT_OFF                     3
#define FALCON_UCODE_TABLE_HDR_V1_SIZE_6                              6u
#define FALCON_UCODE_TABLE_ENTRY_V1_SIZE_6                            6u
#define FALCON_UCODE_DESC_V3_SIZE_44                                  44u
#define NV_BIT_FALCON_UCODE_DESC_HEADER_VDESC_FLAGS_VERSION_AVAILABLE 1u
#define NV_BIT_FALCON_UCODE_DESC_HEADER_VDESC_VERSION_V3              3u
#define FALCON_UCODE_DESC_V3_UCODE_ID_OFF                             38
#define FALCON_UCODE_DESC_V3_SIG_COUNT_OFF                            39
#define BCRT30_RSA3K_SIG_SIZE                                         384u
#define FALCON_APP_IFACE_HDR_V1_HEADER_SIZE_OFF                       1
#define FALCON_APP_IFACE_HDR_V1_ENTRY_SIZE_OFF                        2
#define FALCON_APP_IFACE_HDR_V1_ENTRY_COUNT_OFF                       3
#define FALCON_APP_IFACE_ENTRY_V1_SIZE                                8u
#define FALCON_APPLICATION_INTERFACE_ENTRY_ID_DMEMMAPPER              4u
#define FALCON_APP_IFACE_DMEM_MAPPER_V3_SIZE                          64u
#define FALCON_APPLICATION_INTERFACE_DMEM_MAPPER_V3_CMD_SB            0x19u
#define NV_VBIOS_FWSECLIC_SCRATCH_INDEX_0E                            0x0Eu
#define NV_VBIOS_FWSECLIC_SCRATCH_INDEX_15                            0x15u
#define NV_VBIOS_FWSECLIC_SB_ERR_CODE_MASK                            0xFFFFu

/* GSP-RM boot / RPC / sequencer hardware constants */
#define NV_VGPU_MSG_RESULT_RPC_PENDING                                0xFFFFFFFFu
#define NV_RPC_GSP_RM_ALLOC_HDR_SIZE                                  32u
#define NV_PGC6_BSI_SECURE_SCRATCH_14                                 0x1180F8u
#define NV_PGC6_BSI_SECURE_SCRATCH_14_BOOT_STAGE_3_HANDOFF_VALUE_DONE 0x04000000u
#define NV_PDISP_VGA_WORKSPACE_BASE_STATUS_VALID                      8u
#define VBIOS_WORKSPACE_SIZE                                          0x20000ull
#define NV_PCFG_XVE_REGISTER_MAP_START_OFFSET                         0x088000u
#define INTERRUPT_PROCESSOR_SUSPENDED_VALUE                           0x80000000u

/* Exact Linux 6.12 535.113.01 GspSystemInfo sub-structures */
typedef struct NvBusInfo {
    u16 device_id;
    u16 vendor_id;
    u16 subdevice_id;
    u16 subvendor_id;
    u8 revision_id;
    u8 pad;
} NvBusInfo;

typedef struct NvAcpiDodData {
    u32 status;
    u32 acpi_id_list_len;
    u32 acpi_id_list[16];
} NvAcpiDodData;

typedef struct NvAcpiJtData {
    u32 status;
    u32 jt_caps;
    u16 jt_rev_id;
    u8 b_sbios_caps;
    u8 pad;
} NvAcpiJtData;

typedef struct NvAcpiMuxElem {
    u32 acpi_id;
    u32 mode;
    u32 status;
} NvAcpiMuxElem;

typedef struct NvAcpiMuxData {
    u32 table_len;
    NvAcpiMuxElem mode_table[16];
    NvAcpiMuxElem part_table[16];
} NvAcpiMuxData;

typedef struct NvAcpiCapsData {
    u32 status;
    u32 optimus_caps;
} NvAcpiCapsData;

typedef struct NvAcpiMethodData {
    u8 b_valid;
    u8 pad[3];
    NvAcpiDodData dod;
    NvAcpiJtData jt;
    NvAcpiMuxData mux;
    NvAcpiCapsData caps;
} NvAcpiMethodData;

typedef struct NvGspVfInfo {
    u32 total_vfs;
    u32 first_vf_offset;
    u64 first_vf_bar0;
    u64 first_vf_bar1;
    u64 first_vf_bar2;
    u8 b_64bit_bar0;
    u8 b_64bit_bar1;
    u8 b_64bit_bar2;
    u8 pad[5];
} NvGspVfInfo;

typedef struct NvGspSystemInfo {
    u64 gpu_phys_addr;          /* +0  */
    u64 gpu_phys_fb_addr;       /* +8  */
    u64 gpu_phys_inst_addr;     /* +16 */
    u64 nv_domain_bus_dev_func; /* +24 */
    u64 sim_access_buf_pa;      /* +32 */
    u64 pcie_atomics_op_mask;   /* +40 */
    u64 console_mem_size;       /* +48 */
    u64 max_user_va;            /* +56 */
    u32 pci_cfg_mirror_base;    /* +64 */
    u32 pci_cfg_mirror_size;    /* +68 */
    u8 oor_arch;                /* +72 */
    u8 pad0[7];
    u64 cl_pdb_properties; /* +80 */
    u32 chipset;           /* +88 */
    u8 b_gpu_behind_bridge;
    u8 b_mnoc_available;
    u8 b_upstream_l0s_unsupp;
    u8 b_upstream_l1_unsupp;
    u8 b_upstream_l1_por_supp;
    u8 b_upstream_l1_por_mobile;
    u8 upstream_addr_valid;
    u8 pad1;
    NvBusInfo fhb_bus_info;
    NvBusInfo chipset_id_info;
    NvAcpiMethodData acpi_method_data;
    u32 hypervisor_type;
    u8 b_is_passthru;
    u8 pad3[7];
    u64 sys_timer_offset_ns;
    NvGspVfInfo vf_info;
} NvGspSystemInfo;

typedef char nv_gsp_sysinfo_size_assert[(sizeof(NvGspSystemInfo) == 664) ? 1 : -1];

/* ------------------------------------------- Timing & Falcon register helpers */

static void nv_udelay(u32 us)
{
    u64 end = time_us() + (u64)us;
    while (time_us() < end) {
        _mm_pause();
    }
}

static u32 flcn_rd32(u32 base, u32 off) { return nv_rd32(base + off); }
static void flcn_wr32(u32 base, u32 off, u32 v) { nv_wr32(base + off, v); }
static void flcn_mask32(u32 base, u32 off, u32 m, u32 v) { nv_mask32(base + off, m, v); }

static int flcn_wait_mask(u32 base, u32 off, u32 mask, u32 want, u32 timeout_ms)
{
    u64 deadline = time_us() + (u64)timeout_ms * 1000ull;
    for (;;) {
        if ((flcn_rd32(base, off) & mask) == want) {
            return 1;
        }

        if (time_us() >= deadline) {
            return 0;
        }

        _mm_pause();
    }
}

/* GA102 Falcon reset & core selection (falcon/ga102.c + gm200.c) */
static int ga102_flcn_select_falcon(u32 base)
{
    u32 bcr = base + NV_FLCN_ADDR2_OFF + NV_FLCN2_BCR_CTRL;
    if ((nv_rd32(bcr) & NV_PRISCV_RISCV_BCR_CTRL_CORE_SELECT_RISCV) != 0) {
        nv_wr32(bcr, 0x00000000u);

        if (!flcn_wait_mask(base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BCR_CTRL,
                            NV_PRISCV_RISCV_BCR_CTRL_VALID_TRUE,
                            NV_PRISCV_RISCV_BCR_CTRL_VALID_TRUE, 10u)) {
            return 0;
        }
    }

    return 1;
}

static int ga102_flcn_reset_eng(u32 base)
{
    /* ga102_flcn_reset_prep: wait for engine idle (HWCFG2 bit 31) */
    (void)flcn_rd32(base, NV_FLCN_HWCFG2);
    u64 d0 = time_us() + 150ull;
    while (time_us() < d0) {
        if (flcn_rd32(base, NV_FLCN_HWCFG2) & NV_PFALCON_FALCON_HWCFG2_RESET_READY_TRUE) {
            break;
        }

        _mm_pause();
    }

    /* gp102_flcn_reset_eng: pulse ENGCTL reset bit 0 */
    flcn_mask32(base, NV_FLCN_ENGCTL, NV_PGSP_FALCON_ENGINE_RESET_TRUE,
                NV_PGSP_FALCON_ENGINE_RESET_TRUE);
    nv_udelay(10);
    flcn_mask32(base, NV_FLCN_ENGCTL, NV_PGSP_FALCON_ENGINE_RESET_TRUE, 0x00000000u);
    nv_udelay(10);

    /* ga102_flcn_reset_wait_mem_scrubbing (HWCFG2 bit 12 == 0) */
    flcn_mask32(base, NV_FLCN_MAILBOX0, 0, 0);
    return flcn_wait_mask(base, NV_FLCN_HWCFG2, NV_PFALCON_FALCON_HWCFG2_MEM_SCRUBBING, 0u, 20u);
}

static int ga102_flcn_reset(u32 base)
{
    /* Match gm200_flcn_disable + gm200_flcn_enable. If core is currently locked
       in RISC-V/HS mode from a prior boot, pulse ENGCTL reset first so BCR_CTRL
       accepts the switch back to Falcon mode. */
    if (!ga102_flcn_select_falcon(base)) {
        (void)ga102_flcn_reset_eng(base);

        if (!ga102_flcn_select_falcon(base)) {
            kprintf("nvgpu: flcn(0x%x) select_falcon failed (bcr=0x%x hwcfg2=0x%x)\n", base,
                    flcn_rd32(base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BCR_CTRL),
                    flcn_rd32(base, NV_FLCN_HWCFG2));
            return 0;
        }
    }

    flcn_mask32(base, NV_FLCN_ITFEN, 0x00000003u, 0x00000000u);
    flcn_wr32(base, NV_FLCN_IRQMCLR, 0xFFFFFFFFu);

    if (!ga102_flcn_reset_eng(base)) {
        kprintf("nvgpu: flcn(0x%x) reset_eng failed (hwcfg2=0x%x)\n", base,
                flcn_rd32(base, NV_FLCN_HWCFG2));
        return 0;
    }

    if (!ga102_flcn_select_falcon(base)) {
        kprintf("nvgpu: flcn(0x%x) post-reset select_falcon failed (bcr=0x%x)\n", base,
                flcn_rd32(base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BCR_CTRL));
        return 0;
    }

    flcn_mask32(base, NV_FLCN_MAILBOX0, 0, 0);

    if (!flcn_wait_mask(base, NV_FLCN_HWCFG2, NV_PFALCON_FALCON_HWCFG2_MEM_SCRUBBING, 0u, 20u)) {
        kprintf("nvgpu: flcn(0x%x) mem scrub timeout (hwcfg2=0x%x)\n", base,
                flcn_rd32(base, NV_FLCN_HWCFG2));
        return 0;
    }

    flcn_wr32(base, NV_FLCN_HWCFG1, nv_rd32(NV_PMC_BOOT_0));
    return 1;
}

static int ga102_flcn_reset_riscv(u32 base)
{
    /* Match ga102_gsp_reset(): reset_eng + switch GSP core to RISC-V mode (BCR_CTRL = 0x111) */
    if (!ga102_flcn_reset_eng(base)) {
        return 0;
    }

    flcn_mask32(base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BCR_CTRL, 0x00000111u, 0x00000111u);
    return 1;
}

static int ga102_flcn_riscv_active(u32 base)
{
    return (flcn_rd32(base, NV_FLCN_ADDR2_OFF + NV_FLCN2_RISCV_CPUCTL) &
            NV_PRISCV_RISCV_CPUCTL_ACTIVE_STAT_ACTIVE) != 0;
}

/* GA102 Falcon DMA transfer of 256-byte chunks from sysmem PA into IMEM or DMEM.
 * Matches Linux 6.12 nvkm_falcon_dma_wr() (falcon/base.c):
 *   - For IMEM, DMATRFBASE holds dma_pa >> 8 and DMATRFFBOFFS holds img_off + done,
 *     because Falcon hardware tags each 256-byte IMEM block with DMATRFFBOFFS >> 8.
 *   - For DMEM, DMATRFBASE holds (dma_pa + img_off) >> 8 and DMATRFFBOFFS holds done.
 */
static int ga102_flcn_dma_load(u32 base, u64 dma_pa, u32 img_off, u32 mem_off, u32 size,
                               int is_imem, int is_sec)
{
    if (!size) {
        return 1;
    }

    if ((dma_pa & 0xFFull) || (img_off & 0xFFu) || (mem_off & 0xFFu)) {
        return 0;
    }

    u64 phys = is_imem ? dma_pa : (dma_pa + (u64)img_off);
    u32 fb_base = is_imem ? img_off : 0u;
    flcn_wr32(base, NV_FLCN_DMATRFBASE, (u32)(phys >> 8));
    flcn_wr32(base, NV_FLCN_DMATRFBASE1, (u32)(phys >> 40));

    u32 cmd = (NV_PFALCON_FALCON_DMATRFCMD_SIZE_256B << NV_PFALCON_FALCON_DMATRFCMD_SIZE_SHIFT);

    if (is_imem) {
        cmd |= NV_PFALCON_FALCON_DMATRFCMD_IMEM_TRUE;
    }

    if (is_sec) {
        cmd |= NV_PFALCON_FALCON_DMATRFCMD_SEC;
    }

    u32 done = 0;
    while (done < size) {
        flcn_wr32(base, NV_FLCN_DMATRFMOFFS, mem_off + done);
        flcn_wr32(base, NV_FLCN_DMATRFFBOFFS, fb_base + done);
        flcn_wr32(base, NV_FLCN_DMATRFCMD, cmd);

        if (!flcn_wait_mask(base, NV_FLCN_DMATRFCMD, NV_PFALCON_FALCON_DMATRFCMD_IDLE_TRUE,
                            NV_PFALCON_FALCON_DMATRFCMD_IDLE_TRUE, 2000u)) {
            return 0;
        }

        done += 256u;
    }
    return 1;
}

/* Compute active PKC RSA-3K signature index from fuse mask (ga102_gsp_fwsec_signature). */
static int ga102_select_sig_index(u32 fuse_reg_base, u32 ucode_id, u32 sig_fuse_ver)
{
    if (ucode_id == 0 || !sig_fuse_ver) {
        return -1;
    }

    u32 reg = nv_rd32(fuse_reg_base + (ucode_id - 1u) * 4u);
    if (reg == 0xFFFFFFFFu) {
        return -1;
    }

    u32 hi_bit = 0;
    for (u32 v = reg; v; v >>= 1) {
        hi_bit++;
    }

    u32 fuse_bit = (hi_bit < 32u) ? (1u << hi_bit) : 0u;
    if (!(fuse_bit & sig_fuse_ver)) {
        return -1;
    }

    int idx = 0;
    u32 r = fuse_bit, s = sig_fuse_ver;
    while (!(r & s & 1u)) {
        idx += (int)(s & 1u);
        r >>= 1;
        s >>= 1;
    }
    return idx;
}

/* Load and execute a GA102 BROM HS Falcon binary (booter_load / booter_unload / fwsec). */
static int ga102_run_hs_falcon(u32 flcn_base, u64 dma_pa, u32 imem_img_off, u32 imem_base,
                               u32 imem_size, u32 dmem_img_off, u32 dmem_base, u32 dmem_size,
                               u32 dmem_sign, u32 engine_id, u32 ucode_id, u32 boot_vec,
                               u32 *mbox0_io, u32 *mbox1_io)
{
    if (!ga102_flcn_reset(flcn_base)) {
        kprintf("nvgpu: hs_flcn(0x%x) step=reset failed\n", flcn_base);
        return 0;
    }

    /* Configure FBIF for coherent physical system memory DMA (TRANSCFG[0] = 0x10005). */
    flcn_mask32(flcn_base, NV_FLCN_FBIF_CTL, NV_PFALCON_FBIF_CTL_ALLOW_PHYS_NO_CTX_ALLOW,
                NV_PFALCON_FBIF_CTL_ALLOW_PHYS_NO_CTX_ALLOW);
    flcn_wr32(flcn_base, NV_FLCN_DMACTL, 0x00000000u);
    flcn_mask32(flcn_base, NV_FLCN_TRANSCFG(0), 0x00010007u, 0x00000005u);

    if (!ga102_flcn_dma_load(flcn_base, dma_pa, imem_img_off, imem_base, imem_size, 1, 1)) {
        kprintf("nvgpu: hs_flcn(0x%x) step=imem_dma failed\n", flcn_base);
        return 0;
    }

    if (!ga102_flcn_dma_load(flcn_base, dma_pa, dmem_img_off, dmem_base, dmem_size, 0, 0)) {
        kprintf("nvgpu: hs_flcn(0x%x) step=dmem_dma failed\n", flcn_base);
        return 0;
    }

    /* Program BROM PKC signature metadata (ga102_flcn_fw_boot). */
    flcn_wr32(flcn_base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BROM_PARAADDR, dmem_sign);
    flcn_wr32(flcn_base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BROM_ENGIDMASK, engine_id);
    flcn_wr32(flcn_base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BROM_CURR_UCODE_ID, ucode_id);
    flcn_wr32(flcn_base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BROM_MOD_SEL,
              NV_PFALCON2_FALCON_MOD_SEL_ALGO_RSA3K);

    /* Write mailbox inputs & boot vector, then kick Falcon CPUCTL.START. */
    if (mbox0_io) {
        flcn_wr32(flcn_base, NV_FLCN_MAILBOX0, *mbox0_io);
    }

    if (mbox1_io) {
        flcn_wr32(flcn_base, NV_FLCN_MAILBOX1, *mbox1_io);
    }

    flcn_wr32(flcn_base, NV_FLCN_BOOTVEC, boot_vec);

    if (flcn_rd32(flcn_base, NV_FLCN_CPUCTL) & NV_PFALCON_FALCON_CPUCTL_ALIAS_EN_TRUE) {
        flcn_wr32(flcn_base, NV_FLCN_CPUCTL_ALIAS, NV_PFALCON_FALCON_CPUCTL_ALIAS_STARTCPU_TRUE);
    } else {
        flcn_wr32(flcn_base, NV_FLCN_CPUCTL, NV_PFALCON_FALCON_CPUCTL_STARTCPU_TRUE);
    }

    /* Wait for Falcon HALT (CPUCTL bit 4). */
    if (!flcn_wait_mask(flcn_base, NV_FLCN_CPUCTL, NV_PFALCON_FALCON_CPUCTL_HALTED_TRUE,
                        NV_PFALCON_FALCON_CPUCTL_HALTED_TRUE, 4000u)) {
        kprintf("nvgpu: hs_flcn(0x%x) step=halt_timeout bcr=0x%x brom_err=0x%x\n", flcn_base,
                flcn_rd32(flcn_base, NV_FLCN_ADDR2_OFF + NV_FLCN2_BCR_CTRL),
                flcn_rd32(flcn_base, NV_FLCN_ADDR2_OFF + 0x0001C0u));
        return 0;
    }

    if (mbox0_io) {
        *mbox0_io = flcn_rd32(flcn_base, NV_FLCN_MAILBOX0);
    }

    if (mbox1_io) {
        *mbox1_io = flcn_rd32(flcn_base, NV_FLCN_MAILBOX1);
    }

    return 1;
}

/* ga100_flcn_fw_signature() for booter_load/booter_unload (integer fuse_ver, not bitmask). */
static int ga100_select_booter_sig_index(u32 eng_id, u32 ucode_id, u32 fuse_ver, u32 num_sig)
{
    if (!ucode_id || !num_sig) {
        return -1;
    }

    u32 fuse_base = 0;

    if (eng_id & 0x00000001u) {
        fuse_base = NV_FUSE_OPT_FPF_SEC2_UCODE_BASE;
    } else if (eng_id & 0x00000004u) {
        fuse_base = NV_FUSE_OPT_FPF_NVDEC_UCODE1_VERSION;
    } else if (eng_id & 0x00000400u) {
        fuse_base = NV_FUSE_OPT_FPF_GSP_UCODE_BASE;
    } else {
        return -1;
    }

    u32 reg = nv_rd32(fuse_base + (ucode_id - 1u) * 4u);
    int idx;

    if (reg) {
        u32 reg_ver = 0;
        while (reg) {
            reg_ver++;
            reg >>= 1;
        } /* fls(reg): 1-based bit index */

        if (fuse_ver < reg_ver) {
            return -1;
        }

        idx = (int)(fuse_ver - reg_ver);
    } else {
        idx = (int)(num_sig - 1u);
    }

    return (idx >= 0 && (u32)idx < num_sig) ? idx : -1;
}

/* Parse & execute SEC2 HS booter blob (booter_load or booter_unload). */
static int ga102_run_booter_blob(const NvDmaBuf *blob, u32 mbox0, u32 mbox1)
{
    if (!blob || !blob->cpu || blob->size < sizeof(NvFwBinHdr)) {
        return 0;
    }

    const u8 *raw = (const u8 *)blob->cpu;
    u64 sz = blob->size;
    NvFwBinHdr bh;

    if (!nv_fw_parse_bin(raw, sz, &bh)) {
        kprintf("nvgpu: booter nv_fw_parse_bin failed\n");
        return 0;
    }

    if (bh.header_offset + sizeof(NvFwHsHeaderV2) > sz) {
        kprintf("nvgpu: booter hs header OOB\n");
        return 0;
    }

    NvFwHsHeaderV2 hsh;
    memcpy(&hsh, raw + bh.header_offset, sizeof hsh);

    if ((u64)hsh.meta_data_offset + 12ull > sz || (u64)hsh.patch_loc + 4ull > sz ||
        (u64)hsh.patch_sig + 4ull > sz || (u64)hsh.num_sig + 4ull > sz) {
        kprintf("nvgpu: booter metadata/patch/num_sig offset OOB\n");
        return 0;
    }

    if ((u64)hsh.header_offset + sizeof(NvFwHsLoadHeaderV2) > sz) {
        kprintf("nvgpu: booter load header OOB\n");
        return 0;
    }

    u32 meta[3];
    memcpy(meta, raw + hsh.meta_data_offset, sizeof meta);
    u32 patch_loc = *(const u32 *)(raw + hsh.patch_loc);
    u32 patch_sig = *(const u32 *)(raw + hsh.patch_sig);

    /* hsh.num_sig is a file offset to the u32 signature count (ga102_gsp_booter_ctor). */
    u32 num_sig = *(const u32 *)(raw + hsh.num_sig);
    if (num_sig == 0 || hsh.sig_prod_size < num_sig) {
        kprintf("nvgpu: booter invalid num_sig=%u sig_prod_size=0x%x\n", num_sig,
                hsh.sig_prod_size);
        return 0;
    }

    u32 sig_sz = hsh.sig_prod_size / num_sig;
    NvFwHsLoadHeaderV2 lhdr;
    memcpy(&lhdr, raw + hsh.header_offset, sizeof lhdr);

    if (lhdr.num_apps < 1u) {
        return 0;
    }

    if (patch_loc > bh.data_size || sig_sz > bh.data_size - patch_loc ||
        lhdr.os_data_offset > patch_loc) {
        kprintf("nvgpu: booter patch_loc bounds failed (loc=0x%x sig_sz=0x%x data_off=0x%x "
                "data_sz=0x%x)\n",
                patch_loc, sig_sz, lhdr.os_data_offset, bh.data_size);
        return 0;
    }

    if ((u64)lhdr.app[0].offset + (u64)lhdr.app[0].size > bh.data_size ||
        (u64)lhdr.os_data_offset + (u64)lhdr.os_data_size > bh.data_size) {
        kprintf("nvgpu: booter app/os_data bounds failed\n");
        return 0;
    }

    int sig_idx = ga100_select_booter_sig_index(meta[1], meta[2], meta[0], num_sig);
    if (sig_idx < 0 || (u32)sig_idx >= num_sig) {
        kprintf("nvgpu: SEC2 booter signature index mismatch (idx=%d num_sig=%u eng=0x%x uid=%u "
                "fver=%u)\n",
                sig_idx, num_sig, meta[1], meta[2], meta[0]);
        return 0;
    }

    u64 sig_off = (u64)hsh.sig_prod_offset + (u64)patch_sig + (u64)sig_idx * (u64)sig_sz;
    if (sig_off + sig_sz > sz) {
        kprintf("nvgpu: booter sig_off OOB (0x%llx + 0x%x > 0x%llx)\n", sig_off, sig_sz, sz);
        return 0;
    }

    /* Copy payload into 256-byte padded DMA buffer and patch signature at patch_loc. */
    u64 stage_sz = ((u64)bh.data_size + 255ull) & ~255ull;
    u32 imem_al = (lhdr.app[0].size + 255u) & ~255u;

    u32 dmem_al = (lhdr.os_data_size + 255u) & ~255u;
    if ((u64)lhdr.app[0].offset + imem_al > stage_sz ||
        (u64)lhdr.os_data_offset + dmem_al > stage_sz) {
        stage_sz += 256ull;
    }

    NvDmaBuf stage;

    if (!nv_dma_alloc(&stage, stage_sz)) {
        return 0;
    }

    memcpy(stage.cpu, raw + bh.data_offset, bh.data_size);
    memcpy((u8 *)stage.cpu + patch_loc, raw + sig_off, sig_sz);
    _mm_sfence();

    kprintf("nvgpu: launching SEC2 booter (imem=0x%x@0x%x dmem=0x%x@0x%x sidx=%d/%u mb0=0x%x "
            "mb1=0x%x)\n",
            imem_al, lhdr.app[0].offset, dmem_al, lhdr.os_data_offset, sig_idx, num_sig, mbox0,
            mbox1);
    u32 mb0 = mbox0, mb1 = mbox1;
    int ok = ga102_run_hs_falcon(NV_PSEC_BASE, stage.pa, lhdr.app[0].offset, 0u, imem_al,
                                 lhdr.os_data_offset, 0u, dmem_al, patch_loc - lhdr.os_data_offset,
                                 meta[1], meta[2], lhdr.app[0].offset, &mb0, &mb1);
    nv_dma_free(&stage);

    if (!ok || mb0 != 0) {
        kprintf("nvgpu: SEC2 booter failed (ok=%d mbox0=0x%X mbox1=0x%X cpuctl=0x%x sctl=0x%x "
                "irq=0x%x exci=0x%x fuse=0x%x)\n",
                ok, mb0, mb1, flcn_rd32(NV_PSEC_BASE, NV_FLCN_CPUCTL),
                flcn_rd32(NV_PSEC_BASE, NV_FLCN_SCTL), flcn_rd32(NV_PSEC_BASE, NV_FLCN_IRQSTAT),
                flcn_rd32(NV_PSEC_BASE, 0x0000D0u),
                nv_rd32(NV_FUSE_OPT_FPF_SEC2_UCODE_BASE + (meta[2] - 1u) * 4u));
        return 0;
    }

    return 1;
}

/* ------------------------------------------- VBIOS FWSEC-FRTS / SB */

/* Translate logical VBIOS offset across multi-image Ampere ROM (nvbios_addr). */
static int nv_vbios_xlat(u32 raw_off, u32 need, u32 img0_sz, u32 img_e0_off, u32 vb_sz, u32 *out)
{
    u32 a = raw_off;
    if (a >= img0_sz && img_e0_off) {
        a -= img0_sz;
        a += img_e0_off;
    }

    if (a > vb_sz || need > vb_sz - a) {
        return 0;
    }

    *out = a;
    return 1;
}

/* Locate BIT 'p' (v2) -> PMU table -> Falcon ucode entry type 0x85 (FWSEC) in VBIOS. */
static int nv_vbios_find_fwsec(const u8 *vb, u32 vb_sz, u32 *out_off)
{
    u32 img0_sz = 0, img_e0_off = 0;
    {
        u32 off = 0;
        while (off + PCI_ROM_IMAGE_BLOCK_SIZE <= vb_sz) {
            u16 sig = *(const u16 *)(vb + off);
            if (sig != 0xAA55u && sig != 0xBB77u && sig != 0x4E56u && sig != 0x564Eu) {
                break;
            }

            u32 pcir = *(const u16 *)(vb + off + OFFSETOF_PCI_EXP_ROM_PCI_DATA_STRUCT_PTR);
            if (!pcir || off + pcir + PCI_DATA_STRUCT_SIZE > vb_sz) {
                break;
            }

            u32 psig = *(const u32 *)(vb + off + pcir);
            if (psig != 0x52494350u && psig != 0x53494752u && psig != 0x5344504Eu) {
                break;
            }

            u32 len = (u32) * (const u16 *)(vb + off + pcir + OFFSETOF_PCI_DATA_STRUCT_IMAGE_LEN) *
                      PCI_ROM_IMAGE_BLOCK_SIZE;
            u8 type = vb[off + pcir + OFFSETOF_PCI_DATA_STRUCT_CODE_TYPE];
            u8 ind = vb[off + pcir + OFFSETOF_PCI_DATA_STRUCT_LAST_IMAGE];
            u32 plen = *(const u16 *)(vb + off + pcir + OFFSETOF_PCI_DATA_STRUCT_LEN);

            if (type != 0x70u) {
                u32 npde = (pcir + (plen ? plen : PCI_DATA_STRUCT_SIZE) + 0xFu) & ~0xFu;
                if (off + npde + 16u <= vb_sz && *(const u32 *)(vb + off + npde) == 0x4544504Eu) {
                    u32 nlen =
                        (u32) *
                        (const u16 *)(vb + off + npde + OFFSETOF_PCI_DATA_EXT_STRUCT_SUBIMAGE_LEN) *
                        PCI_ROM_IMAGE_BLOCK_SIZE;
                    if (nlen) {
                        len = nlen;
                    }

                    ind = vb[off + npde + OFFSETOF_PCI_DATA_EXT_STRUCT_LAST_IMAGE];
                }
            } else {
                ind = PCI_LAST_IMAGE;
            }

            if (off == 0) {
                img0_sz = len;
            }

            if (type == 0xE0u && !img_e0_off) {
                img_e0_off = off;
            }

            if (!len || off + len > vb_sz) {
                break;
            }

            off += len;

            if (ind & PCI_LAST_IMAGE) {
                break;
            }
        }
    }
    kprintf("nvgpu: fwsec scan vb_sz=0x%x img0_sz=0x%x img_e0=0x%x\n", vb_sz, img0_sz, img_e0_off);

    u32 bit_off = 0;
    for (u32 i = 0; i + 12u < vb_sz; i++) {
        if (vb[i] == 0xFFu && vb[i + 1] == 0xB8u && vb[i + 2] == 'B' && vb[i + 3] == 'I' &&
            vb[i + 4] == 'T' && vb[i + 5] == 0u) {
            bit_off = i;
            break;
        }
    }

    if (!bit_off) {
        return 0;
    }

    u8 hdr_sz = vb[bit_off + BIT_HEADER_SIZE_OFFSET];
    u8 tok_sz = vb[bit_off + BIT_HEADER_V1_00_TOKEN_SIZE_OFF];
    u8 tok_n = vb[bit_off + BIT_HEADER_V1_00_TOKEN_ENTRIES_OFF];

    if (tok_sz < BIT_TOKEN_V1_00_SIZE_6) {
        return 0;
    }

    u32 pmu_raw = 0;
    for (u8 i = 0; i < tok_n; i++) {
        u32 to = bit_off + hdr_sz + (u32)i * tok_sz;
        if (to + BIT_TOKEN_V1_00_SIZE_6 > vb_sz) {
            break;
        }

        if (vb[to] == BIT_TOKEN_FALCON_DATA && vb[to + 1] == 2u) {
            u16 ptr_off = *(const u16 *)(vb + to + 4);

            u32 xoff = 0;
            if (nv_vbios_xlat(ptr_off, BIT_DATA_FALCON_DATA_V2_SIZE_4, img0_sz, img_e0_off, vb_sz,
                              &xoff)) {
                pmu_raw = *(const u32 *)(vb + xoff);
            }

            break;
        }
    }

    u32 pmu_ptr = 0;
    if (!pmu_raw || !nv_vbios_xlat(pmu_raw, FALCON_UCODE_TABLE_HDR_V1_SIZE_6, img0_sz, img_e0_off,
                                   vb_sz, &pmu_ptr)) {
        return 0;
    }

    u8 phdr = vb[pmu_ptr + FALCON_UCODE_TABLE_HDR_V1_HEADER_SIZE_OFF];
    u8 pent = vb[pmu_ptr + FALCON_UCODE_TABLE_HDR_V1_ENTRY_SIZE_OFF];
    u8 pcnt = vb[pmu_ptr + FALCON_UCODE_TABLE_HDR_V1_ENTRY_COUNT_OFF];

    if (pent < FALCON_UCODE_TABLE_ENTRY_V1_SIZE_6) {
        return 0;
    }

    for (u8 i = 0; i < pcnt; i++) {
        u32 eo = pmu_ptr + phdr + (u32)i * pent;
        if (eo + FALCON_UCODE_TABLE_ENTRY_V1_SIZE_6 > vb_sz) {
            break;
        }

        /* nvbios_pmuEp: type at +0x00, 32-bit data offset at +0x02 */
        if (vb[eo] == 0x85u) {
            u32 raw_ucode = *(const u32 *)(vb + eo + 2);

            u32 ucode_off = 0;
            if (nv_vbios_xlat(raw_ucode, FALCON_UCODE_DESC_V3_SIZE_44, img0_sz, img_e0_off, vb_sz,
                              &ucode_off)) {
                *out_off = ucode_off;
                return 1;
            }
        }
    }
    return 0;
}

static int ga102_run_fwsec(u32 init_cmd, u64 frts_addr, u64 frts_size)
{
    u32 vb_cap = 1024u << 10; /* 1 MB to cover full GA102 multi-image VBIOS */
    u64 vb_pages = vb_cap / PAGE_SIZE;

    u8 *vb = (u8 *)pages_alloc(vb_pages, 1);
    if (!vb) {
        return 0;
    }

    u32 vb_sz = 0;
    if (!nv_vbios_read(vb, vb_cap, &vb_sz)) {
        kprintf("nvgpu: fwsec(0x%X): nv_vbios_read failed\n", init_cmd);
        pages_free(vb, vb_pages);
        return 0;
    }

    u32 fwsec_off = 0;
    if (!nv_vbios_find_fwsec(vb, vb_sz, &fwsec_off) ||
        fwsec_off + FALCON_UCODE_DESC_V3_SIZE_44 > vb_sz) {
        kprintf("nvgpu: fwsec(0x%X): BIT/PMU 0x85 entry not found (vb_sz=0x%x)\n", init_cmd, vb_sz);
        pages_free(vb, vb_pages);
        return 0;
    }

    kprintf("nvgpu: fwsec(0x%X): found desc at 0x%x\n", init_cmd, fwsec_off);

    u32 hdr_w = *(const u32 *)(vb + fwsec_off);
    u32 desc_sz = (hdr_w >> 16) & 0xFFFFu;

    u32 desc_ver = (hdr_w >> 8) & 0xFFu;
    if (!(hdr_w & NV_BIT_FALCON_UCODE_DESC_HEADER_VDESC_FLAGS_VERSION_AVAILABLE) ||
        desc_ver != NV_BIT_FALCON_UCODE_DESC_HEADER_VDESC_VERSION_V3 ||
        fwsec_off + desc_sz > vb_sz) {
        kprintf("nvgpu: fwsec(0x%X): unsupported desc hdr=0x%08x ver=%u sz=0x%x\n", init_cmd, hdr_w,
                desc_ver, desc_sz);
        pages_free(vb, vb_pages);
        return 0;
    }

    /* Decode nvkm_falcon_ucode_desc_v3 (fwsec.c) */
    const u8 *d = vb + fwsec_off;
    u32 pkc_off = *(const u32 *)(d + 8);
    u32 if_off = *(const u32 *)(d + 12);
    u32 imem_base = *(const u32 *)(d + 16);
    u32 imem_sz = *(const u32 *)(d + 20);
    u32 dmem_base = *(const u32 *)(d + 28);
    u32 dmem_sz = *(const u32 *)(d + 32);
    u16 eng_mask = *(const u16 *)(d + 36);
    u8 ucode_id = d[FALCON_UCODE_DESC_V3_UCODE_ID_OFF];
    u8 sig_cnt = d[FALCON_UCODE_DESC_V3_SIG_COUNT_OFF];
    u16 sig_vers = *(const u16 *)(d + 40);
    u32 dmem_al = (dmem_sz + 255u) & ~255u;

    if ((u64)fwsec_off + desc_sz + imem_sz + dmem_sz > vb_sz || !sig_cnt) {
        pages_free(vb, vb_pages);
        return 0;
    }

    NvDmaBuf img;

    if (!nv_dma_alloc(&img, (u64)imem_sz + (u64)dmem_al)) {
        pages_free(vb, vb_pages);
        return 0;
    }

    memcpy(img.cpu, vb + fwsec_off + desc_sz, (usize)imem_sz + (usize)dmem_sz);

    /* Patch PKC RSA-3K signature (384 bytes) into DMEM at pkc_off */
    int sidx = ga102_select_sig_index(NV_FUSE_OPT_FPF_GSP_UCODE_BASE, ucode_id, sig_vers);
    if (sidx < 0 || (u32)sidx >= sig_cnt) {
        kprintf("nvgpu: fwsec(0x%X): sig index mismatch (sidx=%d sig_cnt=%u ucode_id=%u "
                "sig_vers=0x%x)\n",
                init_cmd, sidx, sig_cnt, ucode_id, sig_vers);
        nv_dma_free(&img);
        pages_free(vb, vb_pages);
        return 0;
    }

    u32 sig_src = fwsec_off + FALCON_UCODE_DESC_V3_SIZE_44 + (u32)sidx * BCRT30_RSA3K_SIG_SIZE;
    if (!nv_span_ok(sig_src, BCRT30_RSA3K_SIG_SIZE, vb_sz) ||
        !nv_span_ok(pkc_off, BCRT30_RSA3K_SIG_SIZE, dmem_al)) {
        kprintf("nvgpu: fwsec(0x%X): sig bounds failed (src=0x%x pkc=0x%x dmem_al=0x%x)\n",
                init_cmd, sig_src, pkc_off, dmem_al);
        nv_dma_free(&img);
        pages_free(vb, vb_pages);
        return 0;
    }

    memcpy((u8 *)img.cpu + imem_sz + pkc_off, vb + sig_src, BCRT30_RSA3K_SIG_SIZE);

    /* Patch DMEMMAPPER command structure at if_off (fwsec.c: nvkm_gsp_fwsec_patch) */
    int patched_dm = 0;

    u8 *dmem = (u8 *)img.cpu + imem_sz;
    if (nv_span_ok(if_off, 4u, dmem_al) && dmem[if_off] == 1u) {
        u8 ahdr = dmem[if_off + FALCON_APP_IFACE_HDR_V1_HEADER_SIZE_OFF];
        u8 alen = dmem[if_off + FALCON_APP_IFACE_HDR_V1_ENTRY_SIZE_OFF];
        u8 acnt = dmem[if_off + FALCON_APP_IFACE_HDR_V1_ENTRY_COUNT_OFF];
        for (u8 i = 0; i < acnt; i++) {
            u32 ao = if_off + ahdr + (u32)i * alen;
            if (!nv_span_ok(ao, FALCON_APP_IFACE_ENTRY_V1_SIZE, dmem_al)) {
                break;
            }

            u32 app_id = *(const u32 *)(dmem + ao);

            u32 app_dm = *(const u32 *)(dmem + ao + 4);
            if (app_id == FALCON_APPLICATION_INTERFACE_ENTRY_ID_DMEMMAPPER &&
                nv_span_ok(app_dm, FALCON_APP_IFACE_DMEM_MAPPER_V3_SIZE, dmem_al)) {
                u32 cmd_in_off = *(const u32 *)(dmem + app_dm + 8);
                *(u32 *)(dmem + app_dm + 44) = init_cmd; /* v3.init_cmd */

                if (nv_span_ok(cmd_in_off, 48u, dmem_al)) {
                    u8 *fc = dmem + cmd_in_off;
                    *(u32 *)(fc + 0) = 1u;  /* read_vbios.ver */
                    *(u32 *)(fc + 4) = 24u; /* read_vbios.hdr */
                    *(u64 *)(fc + 8) = 0ull;
                    *(u32 *)(fc + 16) = 0u;
                    *(u32 *)(fc + 20) = 2u; /* flags = 2 */

                    if (init_cmd == 0x15u) { /* CMD_FRTS */
                        *(u32 *)(fc + 24) = 1u;
                        *(u32 *)(fc + 28) = 20u;
                        *(u32 *)(fc + 32) = (u32)(frts_addr >> 12);
                        *(u32 *)(fc + 36) = (u32)(frts_size >> 12);
                        *(u32 *)(fc + 40) = 2u; /* REGION_TYPE_FB */
                    }

                    patched_dm = 1;
                }

                break;
            }
        }
    }

    if (!patched_dm) {
        kprintf("nvgpu: fwsec(0x%X): DMEMMAPPER patch failed (if_off=0x%x dmem[if_off]=0x%x)\n",
                init_cmd, if_off, (if_off < dmem_al) ? dmem[if_off] : 0xFFu);
        nv_dma_free(&img);
        pages_free(vb, vb_pages);
        return 0;
    }

    kprintf(
        "nvgpu: fwsec(0x%X): launching HS falcon (imem=0x%x dmem=0x%x sidx=%d eng=0x%x uid=%u)\n",
        init_cmd, imem_sz, dmem_sz, sidx, eng_mask, ucode_id);
    _mm_sfence();

    u32 mb0 = 0;
    int ok =
        ga102_run_hs_falcon(NV_PGSP_BASE, img.pa, 0u, imem_base, (imem_sz + 255u) & ~255u, imem_sz,
                            dmem_base, dmem_al, pkc_off, eng_mask, ucode_id, 0u, &mb0, NULL);

    nv_dma_free(&img);
    pages_free(vb, vb_pages);

    if (!ok || mb0 != 0) {
        kprintf("nvgpu: fwsec(0x%X) failed (ok=%d mb0=0x%X)\n", init_cmd, ok, mb0);
        return 0;
    }

    if (init_cmd == 0x15u) {
        u32 err =
            nv_rd32(NV_PBUS_VBIOS_SCRATCH_BASE + NV_VBIOS_FWSECLIC_SCRATCH_INDEX_0E * 4u) >> 16;
        if (err) {
            kprintf("nvgpu: fwsec-frts reported error 0x%X\n", err);
            return 0;
        }

        u32 wpr2_hi = nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI);
        if (wpr2_hi == 0) {
            kprintf("nvgpu: fwsec-frts completed but WPR2_ADDR_HI is 0\n");
            return 0;
        }

        kprintf("nvgpu: fwsec-frts OK (WPR2_LO=0x%08x WPR2_HI=0x%08x)\n",
                nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_LO), wpr2_hi);
    }

    return 1;
}

/* ------------------------------------------- Radix-3 & FB layout helpers */

int nvgpu_gsp_build_radix3(const NvDmaBuf *src, NvDmaBuf *lvl0, NvDmaBuf *lvl1, NvDmaBuf *lvl2)
{
    if (!src || !src->cpu || !src->size) {
        return 0;
    }

    u64 npages = (src->size + NV_GSP_PAGE_SIZE - 1ull) / NV_GSP_PAGE_SIZE;
    u64 lvl2_sz = ((npages * 8ull) + NV_GSP_PAGE_SIZE - 1ull) & ~(NV_GSP_PAGE_SIZE - 1ull);

    u64 lvl2_pgs = lvl2_sz / NV_GSP_PAGE_SIZE;
    if (lvl2_pgs == 0 || lvl2_pgs > 512ull) {
        return 0;
    }

    if (!nv_dma_alloc(lvl0, NV_GSP_PAGE_SIZE)) {
        return 0;
    }

    if (!nv_dma_alloc(lvl1, NV_GSP_PAGE_SIZE)) {
        nv_dma_free(lvl0);
        return 0;
    }

    if (!nv_dma_alloc(lvl2, lvl2_sz)) {
        nv_dma_free(lvl1);
        nv_dma_free(lvl0);
        return 0;
    }

    /* Because src is physically contiguous DMA memory, page i is src->pa + i*4096. */
    ((u64 *)lvl0->cpu)[0] = lvl1->pa;
    u64 *p1 = (u64 *)lvl1->cpu;
    for (u64 i = 0; i < lvl2_pgs; i++) {
        p1[i] = lvl2->pa + i * NV_GSP_PAGE_SIZE;
    }
    u64 *p2 = (u64 *)lvl2->cpu;
    for (u64 i = 0; i < npages; i++) {
        p2[i] = src->pa + i * NV_GSP_PAGE_SIZE;
    }
    _mm_sfence();
    return 1;
}

void nvgpu_gsp_calc_fb_layout(NvGspState *g, u64 fb_size, u64 vga_ws_off)
{
    g->fb_size = fb_size;

    if (!vga_ws_off || vga_ws_off >= fb_size) {
        vga_ws_off = fb_size - (u64)NV_PRAMIN_SIZE;
    }

    g->vga_ws_off = vga_ws_off;
    g->vga_ws_size = fb_size - vga_ws_off;

    /* Exact r535_gsp_oneinit() top-down WPR2 layout (r535.c:2560-2593). */
    g->wpr2_end = vga_ws_off & ~(WPR_ALIGNMENT - 1ull);
    g->wpr2_frts_size = 0x100000ull;
    g->wpr2_frts_off = g->wpr2_end - g->wpr2_frts_size;

    g->wpr2_boot_size = g->fw_bl_bytes ? g->fw_bl_bytes : g->fw_bl.size;
    g->wpr2_boot_off = (g->wpr2_frts_off - g->wpr2_boot_size) & ~0xFFFull;

    g->wpr2_elf_size = g->fw_elf_bytes ? g->fw_elf_bytes : g->fw_elf.size;
    g->wpr2_elf_off = (g->wpr2_boot_off - g->wpr2_elf_size) & ~0xFFFFull;

    u64 fb_gb = (fb_size + (1ull << 30) - 1ull) >> 30;

    u64 heap_sz = NV_GSP_GA102_OS_CARVEOUT + NV_GSP_GA102_HEAP_BASE +
                  (((NV_GSP_HEAP_PER_GB * fb_gb) + 0xFFFFFull) & ~0xFFFFFull) +
                  NV_GSP_HEAP_CLIENT_ALLOC;
    if (heap_sz < NV_GSP_GA102_HEAP_MIN) {
        heap_sz = NV_GSP_GA102_HEAP_MIN;
    }

    g->wpr2_heap_off = (g->wpr2_elf_off - heap_sz) & ~0xFFFFFull;
    g->wpr2_heap_size = (g->wpr2_elf_off - g->wpr2_heap_off) & ~0xFFFFFull;

    g->wpr2_start = (g->wpr2_heap_off - sizeof(NvGspWprMeta)) & ~0xFFFFFull;
    g->non_wpr_heap_size = 0x100000ull;
    g->non_wpr_heap_off = g->wpr2_start - g->non_wpr_heap_size;
}

/* ------------------------------------------- Shared cmdq/msgq RPC transport */

u32 nvgpu_gsp_msg_checksum(const void *buf, u32 bytes)
{
    const u64 *p = (const u64 *)buf;
    u32 n = bytes / 8u;
    u64 acc = 0;
    for (u32 i = 0; i < n; i++) {
        acc ^= p[i];
    }
    return (u32)(acc >> 32) ^ (u32)acc;
}

static u64 nv_libos_id8(const char *s)
{
    u64 id = 0;
    for (int i = 0; i < 8 && s[i]; i++) {
        id = (id << 8) | (u8)s[i];
    }
    return id;
}

static void nv_fill_pte_array(u64 *ptes, u64 pa, u64 size)
{
    u64 np = (size + NV_GSP_PAGE_SIZE - 1ull) / NV_GSP_PAGE_SIZE;
    for (u64 i = 0; i < np; i++) {
        ptes[i] = pa + i * NV_GSP_PAGE_SIZE;
    }
}

static int gsp_cmdq_send(u32 fn, const void *payload, u32 payload_len)
{
    NvGspState *g = &g_nv_gsp;

    if (payload_len >
        16u * (u32)NV_GSP_PAGE_SIZE - (u32)sizeof(NvGspMsgHdr) - (u32)sizeof(NvGspRpcHdr)) {
        return 0;
    }

    u32 rpc_len = (u32)sizeof(NvGspRpcHdr) + payload_len;
    u32 total = ((u32)sizeof(NvGspMsgHdr) + rpc_len + ((u32)NV_GSP_PAGE_SIZE - 1u)) &
                ~((u32)NV_GSP_PAGE_SIZE - 1u);

    u32 elems = total / (u32)NV_GSP_PAGE_SIZE;
    if (elems == 0 || elems > 16u || elems >= g->q_cnt) {
        return 0;
    }

    u64 np = total / PAGE_SIZE;

    u8 *pkt = (u8 *)pages_alloc(np, 1);
    if (!pkt) {
        return 0;
    }

    NvGspMsgHdr *mh = (NvGspMsgHdr *)pkt;
    NvGspRpcHdr *rh = (NvGspRpcHdr *)(pkt + sizeof(NvGspMsgHdr));
    rh->header_version = NV_GSP_RPC_HDR_VERSION;
    rh->signature = NV_GSP_RPC_SIGNATURE;
    rh->length = rpc_len;
    rh->function = fn;
    rh->rpc_result = NV_VGPU_MSG_RESULT_RPC_PENDING;
    rh->rpc_result_private = NV_VGPU_MSG_RESULT_RPC_PENDING;
    rh->sequence = 0u;

    if (payload && payload_len) {
        memcpy(pkt + sizeof(NvGspMsgHdr) + sizeof(NvGspRpcHdr), payload, payload_len);
    }

    u32 seq = g->cmdq_seq;
    mh->sequence = seq;
    mh->elem_count = elems;
    mh->checksum = 0;
    mh->checksum = nvgpu_gsp_msg_checksum(pkt, total);

    u32 wptr = g->cmdq_wptr_shadow;
    u32 off = 0, rem = total;
    while (rem) {
        u64 deadline = time_us() + 2000000ull;
        u32 free_slots = 0;
        for (;;) {
            u32 rptr = *g->cmdq_rptr;
            if (rptr >= g->q_cnt) {
                pages_free(pkt, np);
                return 0;
            }

            free_slots = (rptr + g->q_cnt - wptr - 1u) % g->q_cnt;
            if (free_slots >= 1u) {
                break;
            }

            if (time_us() >= deadline) {
                pages_free(pkt, np);
                return 0;
            }

            _mm_pause();
        }
        u32 contig_slots = g->q_cnt - wptr;
        u32 take_slots = (free_slots < contig_slots) ? free_slots : contig_slots;

        u32 chunk = take_slots * (u32)NV_GSP_PAGE_SIZE;
        if (chunk > rem) {
            chunk = rem;
        }

        memcpy(g->cmdq_base + (u64)wptr * NV_GSP_PAGE_SIZE, pkt + off, chunk);
        wptr = (wptr + chunk / (u32)NV_GSP_PAGE_SIZE) % g->q_cnt;
        off += chunk;
        rem -= chunk;
    }

    _mm_sfence();
    g->cmdq_seq = seq + 1u;
    g->cmdq_wptr_shadow = wptr;
    *g->cmdq_wptr = wptr;
    _mm_mfence();
    /* Ring GSP cmdq doorbell (r535_gsp_cmdq_push: flcn_wr32(0xC00, 0)). */
    flcn_wr32(NV_PGSP_BASE, NV_FLCN_QUEUE_HEAD(0), 0x00000000u);
    pages_free(pkt, np);
    return 1;
}

static int nv_seq_reg_ok(u32 addr) { return (addr < 0x01000000u && (addr & 3u) == 0); }

/* Execute CPU sequencer commands sent by GSP during boot (rpc_run_cpu_sequencer_v17_00).
 * Struct layout: bufferSizeDWord (+0), cmdIndex (+4), regSaveArea[8] (+8..+39), commandBuffer[]
 * (+40). */
static int gsp_run_cpu_sequencer(const u8 *data, u32 len)
{
    if (len < 40u) {
        return 0;
    }

    u32 cmd_idx = *(const u32 *)(data + 4);
    u32 reg_save[8];
    memcpy(reg_save, data + 8, sizeof reg_save);

    const u8 *p = data + 40u;
    u32 rem = len - 40u;
    u32 idx = 0;

    while (idx < cmd_idx && rem >= 4u) {
        u32 op = *(const u32 *)p;
        u32 pay_dw = 0;
        switch (op) {
        case NV_GSP_SEQ_REG_WRITE: {
            pay_dw = 2u;

            if (rem < 12u) {
                return 0;
            }

            u32 addr = *(const u32 *)(p + 4);
            if (!nv_seq_reg_ok(addr)) {
                return 0;
            }

            nv_wr32(addr, *(const u32 *)(p + 8));
            break;
        }
        case NV_GSP_SEQ_REG_MODIFY: {
            pay_dw = 3u;

            if (rem < 16u) {
                return 0;
            }

            u32 addr = *(const u32 *)(p + 4);
            if (!nv_seq_reg_ok(addr)) {
                return 0;
            }

            nv_mask32(addr, *(const u32 *)(p + 8), *(const u32 *)(p + 12));
            break;
        }
        case NV_GSP_SEQ_REG_POLL: {
            pay_dw = 5u;

            if (rem < 24u) {
                return 0;
            }

            u32 addr = *(const u32 *)(p + 4);
            u32 mask = *(const u32 *)(p + 8);
            u32 val = *(const u32 *)(p + 12);
            u32 usec = *(const u32 *)(p + 16);

            if (!nv_seq_reg_ok(addr)) {
                return 0;
            }

            if (usec == 0 || usec > 4000000u) {
                usec = 4000000u;
            }

            u64 dl = time_us() + (u64)usec;
            int matched = 0;
            while (time_us() < dl) {
                if ((nv_rd32(addr) & mask) == val) {
                    matched = 1;
                    break;
                }

                _mm_pause();
            }

            if (!matched) {
                kprintf("nvgpu: seq REG_POLL timeout reg=0x%x mask=0x%x want=0x%x got=0x%x\n", addr,
                        mask, val, nv_rd32(addr));
            }

            break;
        }
        case NV_GSP_SEQ_DELAY_US: {
            pay_dw = 1u;

            if (rem < 8u) {
                return 0;
            }

            u32 us = *(const u32 *)(p + 4);
            if (us > 10000000u) {
                us = 10000000u; /* cap at 10 s */
            }

            nv_udelay(us);
            break;
        }
        case NV_GSP_SEQ_REG_STORE: {
            pay_dw = 2u;

            if (rem < 12u) {
                return 0;
            }

            u32 addr = *(const u32 *)(p + 4);
            u32 slot = *(const u32 *)(p + 8);

            if (!nv_seq_reg_ok(addr)) {
                return 0;
            }

            u32 v = nv_rd32(addr);

            if (slot < 8u) {
                reg_save[slot] = v;
            }

            break;
        }
        case NV_GSP_SEQ_CORE_RESET:
            if (!ga102_flcn_reset(NV_PGSP_BASE)) {
                return 0;
            }

            flcn_mask32(NV_PGSP_BASE, NV_FLCN_FBIF_CTL, NV_PFALCON_FBIF_CTL_ALLOW_PHYS_NO_CTX_ALLOW,
                        NV_PFALCON_FBIF_CTL_ALLOW_PHYS_NO_CTX_ALLOW);
            flcn_wr32(NV_PGSP_BASE, NV_FLCN_DMACTL, 0u);
            break;
        case NV_GSP_SEQ_CORE_START:
            if (flcn_rd32(NV_PGSP_BASE, NV_FLCN_CPUCTL) & NV_PFALCON_FALCON_CPUCTL_ALIAS_EN_TRUE) {
                flcn_wr32(NV_PGSP_BASE, NV_FLCN_CPUCTL_ALIAS,
                          NV_PFALCON_FALCON_CPUCTL_ALIAS_STARTCPU_TRUE);
            } else {
                flcn_wr32(NV_PGSP_BASE, NV_FLCN_CPUCTL, NV_PFALCON_FALCON_CPUCTL_STARTCPU_TRUE);
            }

            break;
        case NV_GSP_SEQ_CORE_WAIT_HALT:
            if (!flcn_wait_mask(NV_PGSP_BASE, NV_FLCN_CPUCTL, NV_PFALCON_FALCON_CPUCTL_HALTED_TRUE,
                                NV_PFALCON_FALCON_CPUCTL_HALTED_TRUE, 2000u)) {
                return 0;
            }

            break;
        case NV_GSP_SEQ_CORE_RESUME:
            /* Match r535_gsp_rpc_run_cpu_sequencer CORE_RESUME: reset GSP into RISC-V, hand libos
             * PA, kick SEC2. */
            if (!ga102_flcn_reset_riscv(NV_PGSP_BASE)) {
                kprintf("nvgpu: seq CORE_RESUME reset_riscv failed\n");
                return 0;
            }

            flcn_wr32(NV_PGSP_BASE, NV_FLCN_MAILBOX0, (u32)g_nv_gsp.libos.pa);
            flcn_wr32(NV_PGSP_BASE, NV_FLCN_MAILBOX1, (u32)(g_nv_gsp.libos.pa >> 32));

            if (flcn_rd32(NV_PSEC_BASE, NV_FLCN_CPUCTL) & NV_PFALCON_FALCON_CPUCTL_ALIAS_EN_TRUE) {
                flcn_wr32(NV_PSEC_BASE, NV_FLCN_CPUCTL_ALIAS,
                          NV_PFALCON_FALCON_CPUCTL_ALIAS_STARTCPU_TRUE);
            } else {
                flcn_wr32(NV_PSEC_BASE, NV_FLCN_CPUCTL, NV_PFALCON_FALCON_CPUCTL_STARTCPU_TRUE);
            }

            if (!flcn_wait_mask(0u, NV_PGC6_BSI_SECURE_SCRATCH_14,
                                NV_PGC6_BSI_SECURE_SCRATCH_14_BOOT_STAGE_3_HANDOFF_VALUE_DONE,
                                NV_PGC6_BSI_SECURE_SCRATCH_14_BOOT_STAGE_3_HANDOFF_VALUE_DONE,
                                2000u)) {
                kprintf("nvgpu: seq CORE_RESUME timeout waiting 0x1180F8 (val=0x%08x)\n",
                        nv_rd32(NV_PGC6_BSI_SECURE_SCRATCH_14));
                return 0;
            }

            if (flcn_rd32(NV_PSEC_BASE, NV_FLCN_MAILBOX0) != 0) {
                kprintf("nvgpu: seq CORE_RESUME sec2 mbox0=0x%08x\n",
                        flcn_rd32(NV_PSEC_BASE, NV_FLCN_MAILBOX0));
                return 0;
            }

            flcn_wr32(NV_PGSP_BASE, NV_FLCN_OS, g_nv_gsp.app_version);

            if (!ga102_flcn_riscv_active(NV_PGSP_BASE)) {
                kprintf("nvgpu: seq CORE_RESUME GSP riscv not active (0x%08x)\n",
                        flcn_rd32(NV_PGSP_BASE, NV_FLCN_ADDR2_OFF + NV_FLCN2_RISCV_CPUCTL));
                return 0;
            }

            break;
        default: kprintf("nvgpu: seq unknown opcode 0x%x at idx=%u\n", op, idx); return 0;
        }
        u32 step = (1u + pay_dw) * 4u;
        p += step;
        rem -= step;
        idx += 1u + pay_dw;
    }
    return 1;
}

static int gsp_msgq_recv(u32 want_fn, void *rep, u32 rep_cap, u32 *rep_len, u32 timeout_ms)
{
    NvGspState *g = &g_nv_gsp;
    u64 deadline = time_us() + (u64)timeout_ms * 1000ull;

    for (;;) {
        u32 rptr = g->msgq_rptr_shadow;

        u32 wptr = *g->msgq_wptr;
        if (wptr >= g->q_cnt || rptr >= g->q_cnt) {
            s_gsp_rpc_broken = 1;
            return 0;
        }

        u32 used = (wptr + g->q_cnt - rptr) % g->q_cnt;
        if (used == 0) {
            if (time_us() >= deadline) {
                s_gsp_rpc_broken = 1;
                return 0;
            }

            _mm_pause();
            continue;
        }

        const u8 *slot = g->msgq_base + (u64)rptr * NV_GSP_PAGE_SIZE;
        const NvGspRpcHdr *rh = (const NvGspRpcHdr *)(slot + sizeof(NvGspMsgHdr));
        u32 rlen = rh->length;

        u64 max_len = (u64)(g->q_cnt - 1u) * NV_GSP_PAGE_SIZE - (u64)sizeof(NvGspMsgHdr);
        if (rlen < sizeof(NvGspRpcHdr) || (u64)rlen > max_len) {
            s_gsp_rpc_broken = 1;
            return 0;
        }

        u32 need = (u32)(((u64)sizeof(NvGspMsgHdr) + (u64)rlen + (NV_GSP_PAGE_SIZE - 1ull)) /
                         NV_GSP_PAGE_SIZE);
        if (need == 0 || need >= g->q_cnt) {
            s_gsp_rpc_broken = 1;
            return 0;
        }

        if (used < need) {
            if (time_us() >= deadline) {
                s_gsp_rpc_broken = 1;
                return 0;
            }

            _mm_pause();
            continue;
        }

        u64 np = ((u64)rlen + PAGE_SIZE - 1ull) / PAGE_SIZE;

        u8 *tmp = (u8 *)pages_alloc(np, 1);
        if (!tmp) {
            s_gsp_rpc_broken = 1;
            return 0;
        }

        u32 first = (g->q_cnt - rptr) * (u32)NV_GSP_PAGE_SIZE - (u32)sizeof(NvGspMsgHdr);
        if (first > rlen) {
            first = rlen;
        }

        memcpy(tmp, slot + sizeof(NvGspMsgHdr), first);
        u32 nrptr = (rptr + (first + (u32)sizeof(NvGspMsgHdr) + ((u32)NV_GSP_PAGE_SIZE - 1u)) /
                                (u32)NV_GSP_PAGE_SIZE) %
                    g->q_cnt;

        if (rlen > first) {
            u32 tail = rlen - first;
            memcpy(tmp + first, g->msgq_base, tail);
            nrptr = (tail + ((u32)NV_GSP_PAGE_SIZE - 1u)) / (u32)NV_GSP_PAGE_SIZE;
        }

        _mm_mfence();
        g->msgq_rptr_shadow = nrptr;
        *g->msgq_rptr = nrptr;

        NvGspRpcHdr *msg = (NvGspRpcHdr *)tmp;
        msg->length = rlen; /* single source of truth; prevent TOCTOU */
        const u8 *body = tmp + sizeof(NvGspRpcHdr);
        u32 body_len = rlen - (u32)sizeof(NvGspRpcHdr);

        if (msg->function == NV_RPC_EVT_GSP_RUN_CPU_SEQ) {
            u32 seq_cmds = (body_len >= 8u) ? *(const u32 *)(body + 4) : 0u;
            kprintf("nvgpu: gsp cpu_seq (%u dwords)\n", seq_cmds);
            int ok = gsp_run_cpu_sequencer(body, body_len);
            pages_free(tmp, np);

            if (!ok) {
                s_gsp_rpc_broken = 1;
                return 0;
            }

            deadline = time_us() + (u64)timeout_ms * 1000ull;
            continue;
        }

        if (msg->function == NV_RPC_EVT_OS_ERROR_LOG && body_len > 4u) {
            char err_s[128];

            u32 n = body_len - 4u;
            if (n >= sizeof err_s) {
                n = sizeof err_s - 1u;
            }

            memcpy(err_s, body + 4, n);
            err_s[n] = 0;
            kprintf("nvgpu: GSP Xid %u: %s\n", *(const u32 *)body, err_s);
            pages_free(tmp, np);
            continue;
        }

        if (msg->function == NV_RPC_EVT_MMU_FAULT_QUEUED) {
            u32 d0 = (body_len >= 4u) ? *(const u32 *)(body + 0) : 0u;
            u32 d1 = (body_len >= 8u) ? *(const u32 *)(body + 4) : 0u;
            kprintf("nvgpu: GSP MMU_FAULT_QUEUED (len=%u d0=0x%08x d1=0x%08x)\n", body_len, d0, d1);
            pages_free(tmp, np);
            continue;
        }

        if (msg->function == NV_RPC_EVT_RC_TRIGGERED) {
            u32 d0 = (body_len >= 4u) ? *(const u32 *)(body + 0) : 0u;
            u32 d1 = (body_len >= 8u) ? *(const u32 *)(body + 4) : 0u;
            kprintf("nvgpu: GSP RC_TRIGGERED (len=%u d0=0x%08x d1=0x%08x)\n", body_len, d0, d1);
            pages_free(tmp, np);
            continue;
        }

        if (msg->function == want_fn) {
            int ok = (msg->rpc_result == 0);
            if (!ok) {
                kprintf("nvgpu: gsp rpc fn=%u failed rpc_result=0x%x\n", msg->function,
                        msg->rpc_result);
            }

            if (ok && rep && rep_cap) {
                u32 cp = body_len < rep_cap ? body_len : rep_cap;
                memcpy(rep, body, cp);

                if (rep_len) {
                    *rep_len = cp;
                }
            }

            pages_free(tmp, np);
            return ok;
        }

        if (!g->running) {
            kprintf("nvgpu: gsp boot evt fn=0x%x len=%u res=0x%x\n", msg->function, msg->length,
                    msg->rpc_result);
        }

        pages_free(tmp, np);
    }
}

void nvgpu_gsp_poll_events(void)
{
    kmutex_lock(&s_gsp_rpc_mtx);

    NvGspState *g = &g_nv_gsp;
    if (!g->running || !g->shm.cpu || s_gsp_rpc_broken) {
        kmutex_unlock(&s_gsp_rpc_mtx);
        return;
    }

    for (int iter = 0; iter < 32; iter++) {
        u32 rptr = g->msgq_rptr_shadow;

        u32 wptr = *g->msgq_wptr;
        if (wptr >= g->q_cnt || rptr >= g->q_cnt) {
            break;
        }

        u32 used = (wptr + g->q_cnt - rptr) % g->q_cnt;
        if (used == 0) {
            break;
        }

        const u8 *slot = g->msgq_base + (u64)rptr * NV_GSP_PAGE_SIZE;
        const NvGspRpcHdr *rh = (const NvGspRpcHdr *)(slot + sizeof(NvGspMsgHdr));

        /* Only consume asynchronous events; never steal a synchronous RPC reply. */
        if (rh->function < NV_RPC_EVT_FIRST_EVENT) {
            break;
        }

        u32 rlen = rh->length;

        u64 max_len = (u64)(g->q_cnt - 1u) * NV_GSP_PAGE_SIZE - (u64)sizeof(NvGspMsgHdr);
        if (rlen < sizeof(NvGspRpcHdr) || (u64)rlen > max_len) {
            break;
        }

        u32 need = (u32)(((u64)sizeof(NvGspMsgHdr) + (u64)rlen + (NV_GSP_PAGE_SIZE - 1ull)) /
                         NV_GSP_PAGE_SIZE);
        if (need == 0 || need >= g->q_cnt || used < need) {
            break;
        }

        u64 np = ((u64)rlen + PAGE_SIZE - 1ull) / PAGE_SIZE;

        u8 *tmp = (u8 *)pages_alloc(np, 1);
        if (!tmp) {
            break;
        }

        u32 first = (g->q_cnt - rptr) * (u32)NV_GSP_PAGE_SIZE - (u32)sizeof(NvGspMsgHdr);
        if (first > rlen) {
            first = rlen;
        }

        memcpy(tmp, slot + sizeof(NvGspMsgHdr), first);
        u32 nrptr = (rptr + (first + (u32)sizeof(NvGspMsgHdr) + ((u32)NV_GSP_PAGE_SIZE - 1u)) /
                                (u32)NV_GSP_PAGE_SIZE) %
                    g->q_cnt;

        if (rlen > first) {
            u32 tail = rlen - first;
            memcpy(tmp + first, g->msgq_base, tail);
            nrptr = (tail + ((u32)NV_GSP_PAGE_SIZE - 1u)) / (u32)NV_GSP_PAGE_SIZE;
        }

        _mm_mfence();
        g->msgq_rptr_shadow = nrptr;
        *g->msgq_rptr = nrptr;

        NvGspRpcHdr *msg = (NvGspRpcHdr *)tmp;
        const u8 *body = tmp + sizeof(NvGspRpcHdr);

        u32 body_len = rlen - (u32)sizeof(NvGspRpcHdr);
        if (msg->function == NV_RPC_EVT_OS_ERROR_LOG && body_len > 4u) {
            char err_s[128];

            u32 n = body_len - 4u;
            if (n >= sizeof err_s) {
                n = sizeof err_s - 1u;
            }

            memcpy(err_s, body + 4, n);
            err_s[n] = 0;
            kprintf("nvgpu: GSP Xid %u: %s\n", *(const u32 *)body, err_s);
        } else if (msg->function == NV_RPC_EVT_MMU_FAULT_QUEUED) {
            u32 d0 = (body_len >= 4u) ? *(const u32 *)(body + 0) : 0u;
            u32 d1 = (body_len >= 8u) ? *(const u32 *)(body + 4) : 0u;
            kprintf("nvgpu: GSP MMU_FAULT_QUEUED (len=%u d0=0x%08x d1=0x%08x)\n", body_len, d0, d1);
        } else if (msg->function == NV_RPC_EVT_RC_TRIGGERED) {
            u32 d0 = (body_len >= 4u) ? *(const u32 *)(body + 0) : 0u;
            u32 d1 = (body_len >= 8u) ? *(const u32 *)(body + 4) : 0u;
            kprintf("nvgpu: GSP RC_TRIGGERED (len=%u d0=0x%08x d1=0x%08x)\n", body_len, d0, d1);
        } else {
            kprintf("nvgpu: GSP async evt fn=0x%x len=%u res=0x%x\n", msg->function, rlen,
                    msg->rpc_result);
        }

        pages_free(tmp, np);
    }
    kmutex_unlock(&s_gsp_rpc_mtx);
}

int nvgpu_gsp_rpc_call(u32 fn, const void *req, u32 req_len, void *rep, u32 rep_cap, u32 *rep_len)
{
    kmutex_lock(&s_gsp_rpc_mtx);

    if (!g_nv_gsp.running || !g_nv_gsp.shm.cpu || s_gsp_rpc_broken) {
        kmutex_unlock(&s_gsp_rpc_mtx);
        return 0;
    }

    int ok = gsp_cmdq_send(fn, req, req_len);
    if (ok) {
        ok = gsp_msgq_recv(fn, rep, rep_cap, rep_len, 4000u);
    }

    kmutex_unlock(&s_gsp_rpc_mtx);
    return ok;
}

/* RM Alloc: rpc_gsp_rm_alloc_v03_00 (32-byte header:
 * hClient,hParent,hObject,hClass,status,paramsSize,flags,rsvd[4]) */
int nvgpu_gsp_rm_alloc_io(u32 h_client, u32 h_parent, u32 h_obj, u32 cls, void *params, u32 plen)
{
    if (plen > (u32)NV_GSP_PAGE_SIZE - NV_RPC_GSP_RM_ALLOC_HDR_SIZE || (plen && !params)) {
        return 0;
    }

    u32 total = NV_RPC_GSP_RM_ALLOC_HDR_SIZE + plen;

    u8 *buf = (u8 *)pages_alloc(2, 1); /* page 0 = req, page 1 = rep */
    if (!buf) {
        return 0;
    }

    u8 *rep = buf + PAGE_SIZE;

    *(u32 *)(buf + 0) = h_client;
    *(u32 *)(buf + 4) = h_parent;
    *(u32 *)(buf + 8) = h_obj;
    *(u32 *)(buf + 12) = cls;
    *(u32 *)(buf + 16) = 0u;   /* status */
    *(u32 *)(buf + 20) = plen; /* paramsSize */
    *(u32 *)(buf + 24) = 0u;   /* flags */
    *(u32 *)(buf + 28) = 0u;   /* reserved[4] */

    if (params && plen) {
        memcpy(buf + NV_RPC_GSP_RM_ALLOC_HDR_SIZE, params, plen);
    }

    u32 rlen = 0;

    int ok = nvgpu_gsp_rpc_call(NV_RPC_FN_GSP_RM_ALLOC, buf, total, rep, PAGE_SIZE, &rlen);
    if (!ok) {
        kprintf("nvgpu: rm_alloc cls=0x%x h=0x%x RPC failed\n", cls, h_obj);
    } else if (rlen >= 20u && *(const u32 *)(rep + 16) != 0) {
        kprintf("nvgpu: rm_alloc cls=0x%x h=0x%x status=0x%x\n", cls, h_obj,
                *(const u32 *)(rep + 16));
        ok = 0;
    }

    if (ok && params && plen && rlen >= NV_RPC_GSP_RM_ALLOC_HDR_SIZE + plen) {
        memcpy(params, rep + NV_RPC_GSP_RM_ALLOC_HDR_SIZE, plen);
    }

    pages_free(buf, 2);
    return ok;
}

int nvgpu_gsp_rm_alloc(u32 h_client, u32 h_parent, u32 h_obj, u32 cls, const void *params, u32 plen)
{
    if (plen > (u32)NV_GSP_PAGE_SIZE - NV_RPC_GSP_RM_ALLOC_HDR_SIZE || (plen && !params)) {
        return 0;
    }

    u32 total = NV_RPC_GSP_RM_ALLOC_HDR_SIZE + plen;

    u8 *buf = (u8 *)pages_alloc(1, 1);
    if (!buf) {
        return 0;
    }

    *(u32 *)(buf + 0) = h_client;
    *(u32 *)(buf + 4) = h_parent;
    *(u32 *)(buf + 8) = h_obj;
    *(u32 *)(buf + 12) = cls;
    *(u32 *)(buf + 16) = 0u;   /* status */
    *(u32 *)(buf + 20) = plen; /* paramsSize */
    *(u32 *)(buf + 24) = 0u;   /* flags */
    *(u32 *)(buf + 28) = 0u;   /* reserved[4] */

    if (params && plen) {
        memcpy(buf + NV_RPC_GSP_RM_ALLOC_HDR_SIZE, params, plen);
    }

    u8 rep[64];
    u32 rlen = 0;
    int ok = nvgpu_gsp_rpc_call(NV_RPC_FN_GSP_RM_ALLOC, buf, total, rep, sizeof rep, &rlen);
    pages_free(buf, 1);

    if (!ok) {
        kprintf("nvgpu: rm_alloc cls=0x%x h=0x%x RPC failed\n", cls, h_obj);
        return 0;
    }

    if (rlen >= 20u && *(const u32 *)(rep + 16) != 0) {
        kprintf("nvgpu: rm_alloc cls=0x%x h=0x%x status=0x%x\n", cls, h_obj,
                *(const u32 *)(rep + 16));
        return 0;
    }

    return 1;
}

/* RM Control: rpc_gsp_rm_control_v03_00 (24-byte header:
 * hClient,hObject,cmd,status,paramsSize,flags) */
int nvgpu_gsp_rm_ctrl(u32 h_client, u32 h_obj, u32 cmd, void *params, u32 plen)
{
    if (plen > (u32)NV_GSP_PAGE_SIZE - 24u || (plen && !params)) {
        return 0;
    }

    u32 total = 24u + plen;

    u8 *buf = (u8 *)pages_alloc(2, 1); /* page 0 = req, page 1 = rep */
    if (!buf) {
        return 0;
    }

    u8 *rep = buf + PAGE_SIZE;

    *(u32 *)(buf + 0) = h_client;
    *(u32 *)(buf + 4) = h_obj;
    *(u32 *)(buf + 8) = cmd;
    *(u32 *)(buf + 12) = 0u;   /* status */
    *(u32 *)(buf + 16) = plen; /* paramsSize */
    *(u32 *)(buf + 20) = 0u;   /* flags */

    if (params && plen) {
        memcpy(buf + 24, params, plen);
    }

    u32 rlen = 0;

    int ok = nvgpu_gsp_rpc_call(NV_RPC_FN_GSP_RM_CONTROL, buf, total, rep, PAGE_SIZE, &rlen);
    if (!ok) {
        kprintf("nvgpu: rm_ctrl cmd=0x%x h=0x%x RPC failed\n", cmd, h_obj);
    } else if (rlen >= 16u && *(const u32 *)(rep + 12) != 0) {
        kprintf("nvgpu: rm_ctrl cmd=0x%x h=0x%x status=0x%x\n", cmd, h_obj,
                *(const u32 *)(rep + 12));
        ok = 0;
    }

    if (ok && params && plen) {
        if (rlen >= 24u + plen) {
            memcpy(params, rep + 24, plen);
        } else {
            kprintf("nvgpu: rm_ctrl cmd=0x%x short reply rlen=%u want=%u\n", cmd, rlen, 24u + plen);
        }
    }

    pages_free(buf, 2);
    return ok;
}

int nvgpu_gsp_rm_free(u32 h_client, u32 h_parent, u32 h_obj)
{
    u32 req[4] = {h_client, h_parent, h_obj, 0u};
    u32 rep[4];

    u32 rlen = 0;
    if (!nvgpu_gsp_rpc_call(NV_RPC_FN_FREE, req, sizeof req, rep, sizeof rep, &rlen)) {
        return 0;
    }

    if (rlen >= 16u && rep[3] != 0u) {
        kprintf("nvgpu: rm_free h=0x%x status=0x%x\n", h_obj, rep[3]);
        return 0;
    }

    return 1;
}

/* ------------------------------------------- Disk firmware loader & GSP boot */

static int nv_load_fw_file(const char *rel, NvDmaBuf *out, u64 max_bytes)
{
    if (!fs_mounted()) {
        return 0;
    }

    char path[160];
    ksnprintf(path, sizeof path, "\\PetraOS\\firmware\\nvidia\\ga102\\gsp\\%s", rel);

    FsFile *f = NULL;
    if (fs_open(path, 0, &f) != FS_OK) {
        return 0;
    }

    u64 sz = fs_size(f);
    if (sz < 24ull || sz > max_bytes) {
        fs_close(f);
        return 0;
    }

    if (!nv_dma_alloc(out, sz)) {
        fs_close(f);
        return 0;
    }

    i64 got = fs_read(f, 0, out->cpu, sz);
    fs_close(f);

    if (got != (i64)sz) {
        nv_dma_free(out);
        return 0;
    }

    return 1;
}

static void gsp_free_buffers(NvGspState *g)
{
    /* If virtual BAR1 fallback was installed, restore original PD3[0] & flush TLB before freeing
     * tables. */
    if (g->bar1_pd2.cpu && g->bar1_pde_base && g_nv_bar0) {
        u32 saved_win = nv_rd32(NV_PBUS_BAR0_WINDOW);
        nv_wr32(NV_PBUS_BAR0_WINDOW, (u32)(g->bar1_pde_base >> 16));
        (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
        u32 off = (u32)(g->bar1_pde_base & 0xFFFFu);
        nv_wr32(NV_PRAMIN_BASE + off + 0u, (u32)g->bar1_old_pd3);
        nv_wr32(NV_PRAMIN_BASE + off + 4u, (u32)(g->bar1_old_pd3 >> 32));
        (void)nv_rd32(NV_PRAMIN_BASE + off + 0u);
        nv_wr32(NV_PBUS_BAR0_WINDOW, saved_win);
        (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
        nv_wr32(NV_PFB_TLB_INV_PDB_LO, (u32)(g->bar1_pde_base >> 8));
        nv_wr32(NV_PFB_TLB_INV_PDB_HI, (u32)(g->bar1_pde_base >> 40));
        nv_wr32(NV_PFB_TLB_INV_TRIGGER, 0x80000007u);
    }

    nv_dma_free(&g->bar1_pd0);
    nv_dma_free(&g->bar1_pd1);
    nv_dma_free(&g->bar1_pd2);
    g->bar1_mapped = 0;
    nv_dma_free(&g->rx3_lvl2);
    nv_dma_free(&g->rx3_lvl1);
    nv_dma_free(&g->rx3_lvl0);
    nv_dma_free(&g->fw_elf);
    nv_dma_free(&g->fw_sig);
    nv_dma_free(&g->fw_bl);
    nv_dma_free(&g->booter_load);
    nv_dma_free(&g->booter_unload);
    nv_dma_free(&g->libos);
    nv_dma_free(&g->loginit);
    nv_dma_free(&g->logintr);
    nv_dma_free(&g->logrm);
    nv_dma_free(&g->rmargs);
    nv_dma_free(&g->wpr_meta);
    nv_dma_free(&g->shm);
    g->cmdq_wptr = g->cmdq_rptr = g->msgq_wptr = g->msgq_rptr = NULL;
    g->cmdq_base = g->msgq_base = NULL;
    g->q_cnt = 0;
}

/* Stop SEC2/GSP and unload WPR2 before freeing host DMA buffers on any failure after FWSEC-FRTS. */
static void gsp_abort_after_frts(NvGspState *g)
{
    (void)ga102_flcn_reset(NV_PSEC_BASE);
    (void)ga102_flcn_reset(NV_PGSP_BASE);
    (void)ga102_run_fwsec(FALCON_APPLICATION_INTERFACE_DMEM_MAPPER_V3_CMD_SB, 0ull, 0ull);

    if (nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI) != 0) {
        (void)ga102_run_booter_blob(&g->booter_unload, 0xFFu, 0xFFu);
    }

    gsp_free_buffers(g);
}

static u64 nv_pramin_rd64(u64 vram_pa)
{
    u32 saved = nv_rd32(NV_PBUS_BAR0_WINDOW);
    nv_wr32(NV_PBUS_BAR0_WINDOW, (u32)(vram_pa >> 16));
    (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
    u32 off = (u32)(vram_pa & 0xFFFFu);
    u32 lo = nv_rd32(NV_PRAMIN_BASE + off + 0u);
    u32 hi = nv_rd32(NV_PRAMIN_BASE + off + 4u);
    nv_wr32(NV_PBUS_BAR0_WINDOW, saved);
    (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
    return ((u64)hi << 32) | lo;
}

/* Restore 1:1 BAR1 -> VRAM access after GSP-RM switches BAR1 to virtual mode.
 * First tries GA102 hardware BAR1 physical mode (clearing bit 31 of 0xB80F40,
 * matching UEFI GOP and Linux tu102_bar_bar1_fini). If 0xB80F40 is locked in
 * virtual mode, falls back to populating PD3[0] at g->bar1_pde_base.
 */
static int ga102_map_bar1_identity(NvGspState *g)
{
    if (!g || !g_nv_info.bar1_size) {
        return 0;
    }

    u32 b1 = nv_rd32(NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK);
    u64 inst_pa = (u64)(b1 & NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK_PTR_MASK) << 12;
    u64 inst_pdb = inst_pa ? nv_pramin_rd64(inst_pa + 0x200ull) : 0ull;
    u64 old_pd3 = g->bar1_pde_base ? nv_pramin_rd64(g->bar1_pde_base) : 0ull;
    g->bar1_old_pd3 = old_pd3;
    kprintf("nvgpu: BAR1 pre-fix: BLOCK=0x%08x inst_pdb=0x%llx old_pd3[0]=0x%llx\n", b1, inst_pdb,
            old_pd3);

    /* 1. Try hardware BAR1 physical mode (bit 31 = 0 -> direct 1:1 BAR1 == VRAM). */
    nv_mask32(NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK, NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK_MODE_VIRTUAL,
              0x00000000u);
    u64 dl_b1 = time_us() + 100000ull;
    while (nv_rd32(NV_VIRTUAL_FUNCTION_PRIV_BIND_STATUS) & 0x00000003u) {
        if (time_us() >= dl_b1) {
            break;
        }

        _mm_pause();
    }

    u32 b1_after = nv_rd32(NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK);
    if ((b1_after & NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK_MODE_VIRTUAL) == 0) {
        g->bar1_mapped = 1;
        kprintf("nvgpu: BAR1 physical mode enabled (BAR1_BLOCK=0x%08x->0x%08x bind=0x%08x)\n", b1,
                b1_after, nv_rd32(NV_VIRTUAL_FUNCTION_PRIV_BIND_STATUS));
        return 1;
    }

    /* 2. Fallback: virtual BAR1 via 3-page 2MB-leaf GMMU table at g->bar1_pde_base. */
    if (!g->bar1_pde_base) {
        return 0;
    }

    u64 map_bytes = g_nv_info.bar1_size;
    if (map_bytes > (512ull << 20)) {
        map_bytes = 512ull << 20;
    }

    u32 n_2mb = (u32)(map_bytes >> 21);
    if (n_2mb == 0 || n_2mb > 256u) {
        return 0;
    }

    if (!nv_dma_alloc(&g->bar1_pd2, 4096ull) || !nv_dma_alloc(&g->bar1_pd1, 4096ull) ||
        !nv_dma_alloc(&g->bar1_pd0, 4096ull)) {
        nv_dma_free(&g->bar1_pd0);
        nv_dma_free(&g->bar1_pd1);
        nv_dma_free(&g->bar1_pd2);
        return 0;
    }

    ((u64 *)g->bar1_pd2.cpu)[0] = (g->bar1_pd1.pa >> 4) | NV_PDE_APER_SYS_COH | NV_PDE_VOLATILE;
    ((u64 *)g->bar1_pd1.cpu)[0] = (g->bar1_pd0.pa >> 4) | NV_PDE_APER_SYS_COH | NV_PDE_VOLATILE;

    u64 *pd0 = (u64 *)g->bar1_pd0.cpu;
    for (u32 i = 0; i < n_2mb; i++) {
        u64 vram_pa = (u64)i << 21;
        pd0[i * 2u + 0u] = (vram_pa >> 4) | NV_PTE_VALID | NV_PTE_APER_VRAM;
        pd0[i * 2u + 1u] = 0ull;
    }
    _mm_sfence();

    u64 pd3_val = (g->bar1_pd2.pa >> 4) | NV_PDE_APER_SYS_COH | NV_PDE_VOLATILE;
    u32 saved_win = nv_rd32(NV_PBUS_BAR0_WINDOW);
    u32 win = (u32)(g->bar1_pde_base >> 16);
    u32 off = (u32)(g->bar1_pde_base & 0xFFFFu);
    nv_wr32(NV_PBUS_BAR0_WINDOW, win);
    (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
    nv_wr32(NV_PRAMIN_BASE + off + 0u, (u32)pd3_val);
    nv_wr32(NV_PRAMIN_BASE + off + 4u, (u32)(pd3_val >> 32));
    u32 rb_lo = nv_rd32(NV_PRAMIN_BASE + off + 0u);
    u32 rb_hi = nv_rd32(NV_PRAMIN_BASE + off + 4u);
    nv_wr32(NV_PBUS_BAR0_WINDOW, saved_win);
    (void)nv_rd32(NV_PBUS_BAR0_WINDOW);

    if (((u64)rb_hi << 32 | rb_lo) != pd3_val) {
        kprintf("nvgpu: BAR1 PD3 PRAMIN write mismatch (want=0x%llx got=0x%08x%08x)\n", pd3_val,
                rb_hi, rb_lo);
        return 0;
    }

    nv_wr32(NV_PFB_TLB_INV_PDB_LO, (u32)(g->bar1_pde_base >> 8));
    nv_wr32(NV_PFB_TLB_INV_PDB_HI, (u32)(g->bar1_pde_base >> 40));
    nv_wr32(NV_PFB_TLB_INV_TRIGGER, 0x80000007u);
    u64 dl = time_us() + 2000000ull;
    while (nv_rd32(NV_PFB_TLB_INV_TRIGGER) & NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE_TRIGGER_TRUE) {
        if (time_us() >= dl) {
            break;
        }

        _mm_pause();
    }
    g->bar1_mapped = 1;
    kprintf("nvgpu: BAR1 virtual map fallback (%u MB, pd2_pa=0x%llx BAR1_BLOCK=0x%08x)\n",
            n_2mb * 2u, g->bar1_pd2.pa, b1_after);
    return 1;
}

static u32 nv_popcnt32(u32 v)
{
    u32 n = 0;
    while (v) {
        n += (v & 1u);
        v >>= 1;
    }
    return n;
}

int nvgpu_gsp_boot(void)
{
    NvGspState *g = &g_nv_gsp;
    if (g->running) {
        return 1;
    }

    s_gsp_rpc_broken = 0;
    g->attempted = 1;
    g->next_handle = 0xC1000001u;

    /* 1. Load the 4 GA102 r535.113.01 firmware blobs from C:\PetraOS\firmware\nvidia\ga102\gsp\ */
    NvDmaBuf raw_gsp, raw_bl;
    memset(&raw_gsp, 0, sizeof raw_gsp);
    memset(&raw_bl, 0, sizeof raw_bl);

    if (!nv_load_fw_file("booter_load-535.113.01.bin", &g->booter_load, 256ull << 10) ||
        !nv_load_fw_file("booter_unload-535.113.01.bin", &g->booter_unload, 256ull << 10) ||
        !nv_load_fw_file("bootloader-535.113.01.bin", &raw_bl, 256ull << 10) ||
        !nv_load_fw_file("gsp-535.113.01.bin", &raw_gsp, 64ull << 20)) {
        kstrlcpy(g->status_msg,
                 "missing GA102 535.113.01 firmware in C:\\PetraOS\\firmware\\nvidia\\ga102\\gsp\\",
                 sizeof g->status_msg);
        nv_dma_free(&raw_bl);
        nv_dma_free(&raw_gsp);
        gsp_free_buffers(g);
        return 0;
    }

    /* 2. Extract .fwimage and .fwsignature_ga10x from gsp-535.113.01.bin ELF64 */
    const u8 *img_p = NULL, *sig_p = NULL;

    u64 img_sz = 0, sig_sz = 0;
    if (!nv_fw_find_elf64_section((const u8 *)raw_gsp.cpu, raw_gsp.size, ".fwimage", &img_p,
                                  &img_sz) ||
        !nv_fw_find_elf64_section((const u8 *)raw_gsp.cpu, raw_gsp.size, ".fwsignature_ga10x",
                                  &sig_p, &sig_sz)) {
        kstrlcpy(g->status_msg, "invalid gsp-535.113.01.bin ELF64 sections", sizeof g->status_msg);
        nv_dma_free(&raw_bl);
        nv_dma_free(&raw_gsp);
        gsp_free_buffers(g);
        return 0;
    }

    if (!nv_dma_alloc(&g->fw_elf, img_sz) ||
        !nv_dma_alloc(&g->fw_sig, (sig_sz + 255ull) & ~255ull)) {
        kstrlcpy(g->status_msg, "OOM allocating GSP firmware DMA buffers", sizeof g->status_msg);
        nv_dma_free(&raw_bl);
        nv_dma_free(&raw_gsp);
        gsp_free_buffers(g);
        return 0;
    }

    memcpy(g->fw_elf.cpu, img_p, img_sz);
    memcpy(g->fw_sig.cpu, sig_p, sig_sz);
    g->fw_elf_bytes = img_sz;
    nv_dma_free(&raw_gsp);

    /* 3. Extract RISC-V bootloader image & RM_RISCV_UCODE_DESC */
    NvFwBinHdr bl_hdr;

    if (!nv_fw_parse_bin((const u8 *)raw_bl.cpu, raw_bl.size, &bl_hdr) ||
        bl_hdr.header_offset + sizeof(NvRmRiscvUcodeDesc) > raw_bl.size) {
        kstrlcpy(g->status_msg, "invalid bootloader-535.113.01.bin header", sizeof g->status_msg);
        nv_dma_free(&raw_bl);
        gsp_free_buffers(g);
        return 0;
    }

    NvRmRiscvUcodeDesc bdesc;
    memcpy(&bdesc, (const u8 *)raw_bl.cpu + bl_hdr.header_offset, sizeof bdesc);

    if (!nv_dma_alloc(&g->fw_bl, bl_hdr.data_size)) {
        nv_dma_free(&raw_bl);
        gsp_free_buffers(g);
        return 0;
    }

    memcpy(g->fw_bl.cpu, (const u8 *)raw_bl.cpu + bl_hdr.data_offset, bl_hdr.data_size);
    g->fw_bl_bytes = bl_hdr.data_size;
    g->bl_code_off = bdesc.monitor_code_offset;
    g->bl_data_off = bdesc.monitor_data_offset;
    g->bl_manifest_off = bdesc.manifest_offset;
    g->app_version = bdesc.app_version;
    nv_dma_free(&raw_bl);
    g->fw_loaded = 1;

    /* 4. Build Radix-3 page table for the 38 MB GSP ELF */
    if (!nvgpu_gsp_build_radix3(&g->fw_elf, &g->rx3_lvl0, &g->rx3_lvl1, &g->rx3_lvl2)) {
        kstrlcpy(g->status_msg, "failed to build Radix-3 table", sizeof g->status_msg);
        gsp_free_buffers(g);
        return 0;
    }

    /* 5. Compute WPR2 FB layout & execute FWSEC-FRTS (skip if WPR2 already active from prior boot)
     */
    u32 vga_reg = nv_rd32(NV_PDISP_VGA_WORKSPACE_BASE);

    u64 vga_ws = (vga_reg & NV_PDISP_VGA_WORKSPACE_BASE_STATUS_VALID)
                     ? ((u64)(vga_reg & 0xFFFFFF00u) << 8)
                     : (g_nv_info.vram_size - (u64)NV_PRAMIN_SIZE);
    if (vga_ws < g_nv_info.vram_size - (u64)NV_PRAMIN_SIZE) {
        vga_ws = g_nv_info.vram_size - VBIOS_WORKSPACE_SIZE;
    }

    nvgpu_gsp_calc_fb_layout(g, g_nv_info.vram_size, vga_ws);

    if (nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI) != 0) {
        kprintf("nvgpu: WPR2 already locked (lo=0x%08x hi=0x%08x); attempting FWSEC-SB + "
                "booter_unload\n",
                nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_LO), nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI));
        (void)ga102_flcn_reset(NV_PGSP_BASE);
        int sb_ok = ga102_run_fwsec(FALCON_APPLICATION_INTERFACE_DMEM_MAPPER_V3_CMD_SB, 0ull, 0ull);
        u32 sb_err = nv_rd32(NV_PBUS_VBIOS_SCRATCH_BASE + NV_VBIOS_FWSECLIC_SCRATCH_INDEX_15 * 4u) &
                     NV_VBIOS_FWSECLIC_SB_ERR_CODE_MASK;
        kprintf("nvgpu: fwsec-sb ok=%d scratch15=0x%04x\n", sb_ok, sb_err);
        (void)ga102_run_booter_blob(&g->booter_unload, 0xFFu, 0xFFu);
        kprintf("nvgpu: post-unload WPR2 lo=0x%08x hi=0x%08x\n",
                nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_LO), nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI));
    }

    if (!ga102_run_fwsec(0x15u /* CMD_FRTS */, g->wpr2_frts_off, g->wpr2_frts_size)) {
        kstrlcpy(g->status_msg, "VBIOS FWSEC-FRTS failed", sizeof g->status_msg);
        gsp_free_buffers(g);
        return 0;
    }

    /* 6. Allocate shared 256 KB cmdq + 256 KB msgq + PTE page, LibOS args, and WPR meta */
    const u64 q_size = 0x40000ull;
    const u64 pte_cnt = (q_size * 2ull) / NV_GSP_PAGE_SIZE + 1ull;

    const u64 pte_sz = NV_GSP_PAGE_SIZE;
    if (!nv_dma_alloc(&g->shm, pte_sz + q_size * 2ull) || !nv_dma_alloc(&g->libos, 4096ull) ||
        !nv_dma_alloc(&g->loginit, 0x10000ull) || !nv_dma_alloc(&g->logintr, 0x10000ull) ||
        !nv_dma_alloc(&g->logrm, 0x10000ull) || !nv_dma_alloc(&g->rmargs, 4096ull) ||
        !nv_dma_alloc(&g->wpr_meta, 4096ull)) {
        kstrlcpy(g->status_msg, "OOM allocating GSP RPC queues", sizeof g->status_msg);
        gsp_abort_after_frts(g);
        return 0;
    }

    nv_fill_pte_array((u64 *)g->shm.cpu, g->shm.pa, g->shm.size);
    u8 *cmdq_mem = (u8 *)g->shm.cpu + pte_sz;
    u8 *msgq_mem = cmdq_mem + q_size;

    NvMsgqTxHdr *ctx = (NvMsgqTxHdr *)cmdq_mem;
    NvMsgqRxHdr *crx = (NvMsgqRxHdr *)(cmdq_mem + sizeof(NvMsgqTxHdr));
    NvMsgqTxHdr *mtx = (NvMsgqTxHdr *)msgq_mem;
    NvMsgqRxHdr *mrx = (NvMsgqRxHdr *)(msgq_mem + sizeof(NvMsgqTxHdr));

    ctx->version = 0u;
    ctx->size = (u32)q_size;
    ctx->msg_size = (u32)NV_GSP_PAGE_SIZE;
    ctx->msg_count = (u32)((q_size - NV_GSP_PAGE_SIZE) / NV_GSP_PAGE_SIZE);
    ctx->write_ptr = 0u;
    ctx->flags = 1u; /* swap RX pointers */
    ctx->rx_hdr_off = (u32)sizeof(NvMsgqTxHdr);
    ctx->entry_off = (u32)NV_GSP_PAGE_SIZE;

    g->q_cnt = ctx->msg_count;
    g->cmdq_wptr = &ctx->write_ptr;
    g->cmdq_rptr = &mrx->read_ptr;
    g->msgq_wptr = &mtx->write_ptr;
    g->msgq_rptr = &crx->read_ptr;
    g->cmdq_base = cmdq_mem + (u32)NV_GSP_PAGE_SIZE;
    g->msgq_base = msgq_mem + (u32)NV_GSP_PAGE_SIZE;
    g->cmdq_wptr_shadow = 0u;
    g->msgq_rptr_shadow = 0u;

    NvGspArgsCached *rma = (NvGspArgsCached *)g->rmargs.cpu;
    rma->shared_mem_pa = g->shm.pa;
    rma->pte_count = (u32)pte_cnt;
    rma->cmdq_off = pte_sz;
    rma->statq_off = pte_sz + q_size;

    NvLibosRegionArg *la = (NvLibosRegionArg *)g->libos.cpu;
    la[0].id8 = nv_libos_id8("LOGINIT");
    la[0].pa = g->loginit.pa;
    la[0].size = g->loginit.size;
    la[0].kind = NV_LIBOS_KIND_CONTIG;
    la[0].loc = NV_LIBOS_LOC_SYSMEM;
    nv_fill_pte_array((u64 *)g->loginit.cpu + 1, g->loginit.pa, g->loginit.size);

    la[1].id8 = nv_libos_id8("LOGINTR");
    la[1].pa = g->logintr.pa;
    la[1].size = g->logintr.size;
    la[1].kind = NV_LIBOS_KIND_CONTIG;
    la[1].loc = NV_LIBOS_LOC_SYSMEM;
    nv_fill_pte_array((u64 *)g->logintr.cpu + 1, g->logintr.pa, g->logintr.size);

    la[2].id8 = nv_libos_id8("LOGRM");
    la[2].pa = g->logrm.pa;
    la[2].size = g->logrm.size;
    la[2].kind = NV_LIBOS_KIND_CONTIG;
    la[2].loc = NV_LIBOS_LOC_SYSMEM;
    nv_fill_pte_array((u64 *)g->logrm.cpu + 1, g->logrm.pa, g->logrm.size);

    la[3].id8 = nv_libos_id8("RMARGS");
    la[3].pa = g->rmargs.pa;
    la[3].size = g->rmargs.size;
    la[3].kind = NV_LIBOS_KIND_CONTIG;
    la[3].loc = NV_LIBOS_LOC_SYSMEM;

    NvGspWprMeta *wm = (NvGspWprMeta *)g->wpr_meta.cpu;
    wm->magic = NV_GSP_WPR_META_MAGIC;
    wm->revision = NV_GSP_WPR_META_REV;
    wm->sysmem_radix3_elf = g->rx3_lvl0.pa;
    wm->size_radix3_elf = g->wpr2_elf_size;
    wm->sysmem_bootloader = g->fw_bl.pa;
    wm->size_bootloader = g->wpr2_boot_size;
    wm->bl_code_off = g->bl_code_off;
    wm->bl_data_off = g->bl_data_off;
    wm->bl_manifest_off = g->bl_manifest_off;
    wm->sysmem_signature = g->fw_sig.pa;
    wm->size_signature = g->fw_sig.size;
    wm->gsp_fw_rsvd_start = g->non_wpr_heap_off;
    wm->non_wpr_heap_off = g->non_wpr_heap_off;
    wm->non_wpr_heap_size = g->non_wpr_heap_size;
    wm->gsp_fw_wpr_start = g->wpr2_start;
    wm->gsp_fw_heap_off = g->wpr2_heap_off;
    wm->gsp_fw_heap_size = g->wpr2_heap_size;
    wm->gsp_fw_off = g->wpr2_elf_off;
    wm->boot_bin_off = g->wpr2_boot_off;
    wm->frts_off = g->wpr2_frts_off;
    wm->frts_size = g->wpr2_frts_size;
    wm->gsp_fw_wpr_end = g->wpr2_end;
    wm->fb_size = g->fb_size;
    wm->vga_workspace_off = g->vga_ws_off;
    wm->vga_workspace_size = g->vga_ws_size;
    _mm_sfence();

    /* 7. Enqueue initial GSP_SET_SYSTEM_INFO + empty PACKED_REGISTRY_TABLE before booting GSP */
    NvGspSystemInfo sysinfo;
    memset(&sysinfo, 0, sizeof sysinfo);
    sysinfo.gpu_phys_addr = g_nv_info.bar0_pa;
    sysinfo.gpu_phys_fb_addr = g_nv_info.bar1_pa;
    sysinfo.gpu_phys_inst_addr = g_nv_info.bar3_pa;
    sysinfo.nv_domain_bus_dev_func =
        ((u64)g_nv_info.bus << 8) | ((u64)g_nv_info.dev << 3) | g_nv_info.func;
    sysinfo.max_user_va = (1ull << 48);
    sysinfo.pci_cfg_mirror_base = NV_PCFG_XVE_REGISTER_MAP_START_OFFSET;
    sysinfo.pci_cfg_mirror_size = 0x001000u;

    if (!gsp_cmdq_send(NV_RPC_FN_GSP_SET_SYSTEM_INFO, &sysinfo, (u32)sizeof sysinfo)) {
        kstrlcpy(g->status_msg, "failed to enqueue GSP_SET_SYSTEM_INFO", sizeof g->status_msg);
        gsp_abort_after_frts(g);
        return 0;
    }

    /* PACKED_REGISTRY_TABLE: { size = 8, numEntries = 0 } */
    u32 empty_reg[2] = {8u, 0u};

    if (!gsp_cmdq_send(NV_RPC_FN_SET_REGISTRY, empty_reg, sizeof empty_reg)) {
        kstrlcpy(g->status_msg, "failed to enqueue SET_REGISTRY", sizeof g->status_msg);
        gsp_abort_after_frts(g);
        return 0;
    }

    kprintf("nvgpu: BAR1_BLOCK before GSP=0x%08x fb_base=0x%llx bar1_pa=0x%llx\n",
            nv_rd32(NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK), g_boot.fb_base, g_nv_info.bar1_pa);

    /* 8. Reset GSP into RISC-V mode, hand libos PA in MAILBOX0/1, execute SEC2 booter_load */
    if (!ga102_flcn_reset_riscv(NV_PGSP_BASE)) {
        kstrlcpy(g->status_msg, "GSP RISC-V reset failed", sizeof g->status_msg);
        gsp_abort_after_frts(g);
        return 0;
    }

    flcn_wr32(NV_PGSP_BASE, NV_FLCN_MAILBOX0, (u32)g->libos.pa);
    flcn_wr32(NV_PGSP_BASE, NV_FLCN_MAILBOX1, (u32)(g->libos.pa >> 32));

    if (!ga102_run_booter_blob(&g->booter_load, (u32)g->wpr_meta.pa, (u32)(g->wpr_meta.pa >> 32))) {
        kstrlcpy(g->status_msg, "SEC2 booter_load execution failed", sizeof g->status_msg);
        gsp_abort_after_frts(g);
        return 0;
    }

    kprintf("nvgpu: SEC2 booter_load OK (GSP_RISCV_CTL=0x%08x WPR2_LO=0x%08x WPR2_HI=0x%08x)\n",
            flcn_rd32(NV_PGSP_BASE, NV_FLCN_ADDR2_OFF + NV_FLCN2_RISCV_CPUCTL),
            nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_LO), nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI));
    flcn_wr32(NV_PGSP_BASE, NV_FLCN_OS, g->app_version);

    if (!ga102_flcn_riscv_active(NV_PGSP_BASE)) {
        kstrlcpy(g->status_msg, "GSP RISC-V core not active after booter_load",
                 sizeof g->status_msg);
        (void)ga102_flcn_reset(NV_PGSP_BASE);
        (void)ga102_run_fwsec(FALCON_APPLICATION_INTERFACE_DMEM_MAPPER_V3_CMD_SB, 0ull, 0ull);

        if (nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI) != 0) {
            (void)ga102_run_booter_blob(&g->booter_unload, 0xFFu, 0xFFu);
        }

        gsp_free_buffers(g);
        return 0;
    }

    /* 9. Wait for NV_RPC_EVT_GSP_INIT_DONE (handling CPU sequencer events along the way) */
    if (!gsp_msgq_recv(NV_RPC_EVT_GSP_INIT_DONE, NULL, 0, NULL, 10000u)) {
        kprintf("nvgpu: INIT_DONE timeout (cmdq w=%u r=%u, msgq w=%u r=%u, GSP_MB0=0x%08x "
                "MB1=0x%08x RISCV=0x%08x loginit_put=%llu)\n",
                *g->cmdq_wptr, *g->cmdq_rptr, *g->msgq_wptr, *g->msgq_rptr,
                flcn_rd32(NV_PGSP_BASE, NV_FLCN_MAILBOX0),
                flcn_rd32(NV_PGSP_BASE, NV_FLCN_MAILBOX1),
                flcn_rd32(NV_PGSP_BASE, NV_FLCN_ADDR2_OFF + NV_FLCN2_RISCV_CPUCTL),
                *(const u64 *)g->loginit.cpu);
        kstrlcpy(g->status_msg, "timeout waiting for GSP_INIT_DONE", sizeof g->status_msg);
        /* Halt GSP and unload WPR2 BEFORE freeing host DMA buffers so GSP cannot DMA into freed
         * pages. */
        (void)ga102_flcn_reset(NV_PGSP_BASE);
        (void)ga102_run_fwsec(FALCON_APPLICATION_INTERFACE_DMEM_MAPPER_V3_CMD_SB, 0ull, 0ull);

        if (nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI) != 0) {
            (void)ga102_run_booter_blob(&g->booter_unload, 0xFFu, 0xFFu);
        }

        gsp_free_buffers(g);
        return 0;
    }

    g->running = 1;
    /* Populate default GA102 RTX 3080 geometry; overridden if GET_GSP_STATIC_INFO succeeds. */
    g->gpc_count = 6u;
    g->tpc_count = 34u;
    g->sm_count = 68u;
    g->l2_cache_size = 5u << 20;
    g->max_warps_per_sm = 48u;
    g->fb_bus_width =
        (g_nv_info.device == PCI_DEV_NV_RTX3080_12G || g_nv_info.device == PCI_DEV_NV_RTX3080_TI ||
         g_nv_info.device == PCI_DEV_NV_RTX3090 || g_nv_info.device == PCI_DEV_NV_RTX3090_TI)
            ? 384u
            : 320u;

    /* 10. Query GSP static config (exact sizeof(GspStaticConfigInfo) = 2168 B) */
    const u32 gsci_sz = 2168u;
    u8 *sc_req = (u8 *)pages_alloc(1, 1);

    u8 *sc = (u8 *)pages_alloc(1, 1);
    if (sc_req && sc) {
        u32 sc_len = 0;
        if (nvgpu_gsp_rpc_call(NV_RPC_FN_GET_GSP_STATIC_INFO, sc_req, gsci_sz, sc, PAGE_SIZE,
                               &sc_len) &&
            sc_len >= gsci_sz) {
            u32 gpc_mask = *(const u32 *)(sc + 292u);
            u32 gpcs = 0, tpcs = 0;
            for (u32 i = 0; i < 32u; i++) {
                if (gpc_mask & (1u << i)) {
                    gpcs++;
                    u32 tpc_mask = *(const u32 *)(sc + 296u + i * 8u + 4u);
                    tpcs += nv_popcnt32(tpc_mask);
                }
            }

            if (gpcs) {
                g->gpc_count = gpcs;
            }

            if (tpcs) {
                g->tpc_count = tpcs;
                g->sm_count = tpcs * 2u; /* GA102: 2 SMs per TPC */
            }

            u32 warps = *(const u32 *)(sc + 1708u + 12u);
            if (warps) {
                g->max_warps_per_sm = warps;
            }

            u32 bw = *(const u32 *)(sc + 1764u);
            if (bw) {
                g->fb_bus_width = bw;
            }

            u32 l2 = *(const u32 *)(sc + 1776u);
            if (l2) {
                g->l2_cache_size = l2;
            }

            g->bar1_pde_base = *(const u64 *)(sc + 2088u);
            g->bar2_pde_base = *(const u64 *)(sc + 2096u);
            g->h_internal_client = *(const u32 *)(sc + 2152u);
            g->h_internal_device = *(const u32 *)(sc + 2156u);
            g->h_internal_subdev = *(const u32 *)(sc + 2160u);

            char gpu_name[64];
            memcpy(gpu_name, sc + 1820u, sizeof gpu_name - 1u);
            gpu_name[sizeof gpu_name - 1u] = 0;
            kprintf("nvgpu: static config: %s GPC=%u TPC=%u SM=%u L2=%uKB bus=%u-bit "
                    "bar1_pdb=0x%llx bar2_pdb=0x%llx\n",
                    gpu_name, g->gpc_count, g->tpc_count, g->sm_count, g->l2_cache_size >> 10,
                    g->fb_bus_width, g->bar1_pde_base, g->bar2_pde_base);

            /* Immediately restore 1:1 BAR1 mapping so the UEFI GOP framebuffer stays live! */
            (void)ga102_map_bar1_identity(g);
        } else {
            kprintf("nvgpu: GET_GSP_STATIC_INFO failed (sc_len=%u)\n", sc_len);
        }
    }

    if (sc_req) {
        pages_free(sc_req, 1);
    }

    if (sc) {
        pages_free(sc, 1);
    }

    g->rm_root = g->next_handle++;
    g->rm_dev = g->next_handle++;
    g->rm_subdev = g->next_handle++;

    /* NV0000_ALLOC_PARAMETERS (108 B): hClient, processID, processName[100] */
    u8 root_params[108];
    memset(root_params, 0, sizeof root_params);
    *(u32 *)(root_params + 0) = g->rm_root;
    *(u32 *)(root_params + 4) = 0xFFFFFFFFu;

    /* NV0080_ALLOC_PARAMETERS (56 B): deviceId, hClientShare, hTargetClient, hTargetDevice, flags,
     * pad, va[3], vaMode, pad */
    u8 dev_params[56];
    memset(dev_params, 0, sizeof dev_params);
    *(u32 *)(dev_params + 4) = g->rm_root;

    /* NV2080_ALLOC_PARAMETERS (4 B): subDeviceId */
    u32 sub_params = 0u;

    int ok_root = nvgpu_gsp_rm_alloc(g->rm_root, g->rm_root, g->rm_root, NV_CLS_ROOT, root_params,
                                     (u32)sizeof root_params);
    int ok_dev = ok_root && nvgpu_gsp_rm_alloc(g->rm_root, g->rm_root, g->rm_dev, NV_CLS_DEVICE,
                                               dev_params, (u32)sizeof dev_params);
    int ok_sub = ok_dev && nvgpu_gsp_rm_alloc(g->rm_root, g->rm_dev, g->rm_subdev, NV_CLS_SUBDEVICE,
                                              &sub_params, (u32)sizeof sub_params);

    if (!ok_root) {
        g->rm_root = 0;
    }

    if (!ok_dev) {
        g->rm_dev = 0;
    }

    if (!ok_sub) {
        g->rm_subdev = 0;
    }

    kprintf("nvgpu: RM handles root=%d dev=%d subdev=%d\n", ok_root, ok_dev, ok_sub);

    kstrlcpy(g->status_msg, "GSP-RM 535.113.01 online", sizeof g->status_msg);
    kprintf("nvgpu: GSP-RM 535.113.01 booted cleanly (WPR2 0x%llX..0x%llX, temp=%u C)\n",
            g->wpr2_start, g->wpr2_end, nvgpu_read_temp_c());
    return 1;
}

void nvgpu_gsp_shutdown(void)
{
    NvGspState *g = &g_nv_gsp;
    u8 req[8];
    memset(req, 0, sizeof req);

    nvgpu_gr_shutdown();

    /* Send UNLOADING_GUEST and clear running under the RPC mutex so concurrent
       callers bail cleanly AND nv_vbios_read() allows FWSEC-SB (0x19) below. */
    kmutex_lock(&s_gsp_rpc_mtx);

    if (!g->running) {
        kmutex_unlock(&s_gsp_rpc_mtx);
        return;
    }

    if (!s_gsp_rpc_broken && g->shm.cpu &&
        gsp_cmdq_send(NV_RPC_FN_UNLOADING_GUEST, req, sizeof req)) {
        (void)gsp_msgq_recv(NV_RPC_FN_UNLOADING_GUEST, NULL, 0, NULL, 4000u);
    }

    g->running = 0;
    kmutex_unlock(&s_gsp_rpc_mtx);

    (void)flcn_wait_mask(NV_PGSP_BASE, NV_FLCN_MAILBOX0, INTERRUPT_PROCESSOR_SUSPENDED_VALUE,
                         INTERRUPT_PROCESSOR_SUSPENDED_VALUE, 2000u);
    (void)ga102_flcn_reset(NV_PGSP_BASE);
    (void)ga102_run_fwsec(FALCON_APPLICATION_INTERFACE_DMEM_MAPPER_V3_CMD_SB, 0ull, 0ull);

    if (nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI) != 0) {
        (void)ga102_run_booter_blob(&g->booter_unload, 0xFFu, 0xFFu);
    }

    kstrlcpy(g->status_msg, "GSP-RM unloaded", sizeof g->status_msg);
    gsp_free_buffers(g);
}

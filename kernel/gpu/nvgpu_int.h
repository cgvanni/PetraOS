/* nvgpu_int.h -- internal declarations, GA102 registers, r535 GSP-RM structs,
 * 5-level GMMU page table definitions, and GPFIFO/context state for nvgpu*.c.
 *
 * Register offsets and r535.113.01 GSP-RM layouts cross-checked against
 * Linux 6.12 drivers/gpu/drm/nouveau/{include/nvrm/535.113.01,nvkm}.
 */
#pragma once
#include "nvgpu.h"
#include "file32.h"
#include "pe.h"

/* PCI / ELF / PCI Expansion ROM constants */
#ifndef PCI_BASE_CLASS_DISPLAY
#define PCI_BASE_CLASS_DISPLAY                      0x03
#endif
#ifndef PCI_REVISION_ID
#define PCI_REVISION_ID                             0x08
#endif
#ifndef ELFMAG0
#define ELFMAG0                                     0x7Fu
#endif
#ifndef EI_CLASS
#define EI_CLASS                                    4
#endif
#ifndef EI_DATA
#define EI_DATA                                     5
#endif
#ifndef EI_VERSION
#define EI_VERSION                                  6
#endif
#ifndef ELFCLASS64
#define ELFCLASS64                                  2u
#endif
#ifndef ELFDATA2LSB
#define ELFDATA2LSB                                 1u
#endif
#ifndef EV_CURRENT
#define EV_CURRENT                                  1u
#endif
#define ELF64_EHDR_SIZE                             64u
#define ELF64_SHDR_SIZE                             64u

#define PCI_ROM_IMAGE_BLOCK_SIZE                    512u
#define PCI_DATA_STRUCT_SIZE                        24u
#define OFFSETOF_PCI_EXP_ROM_PCI_DATA_STRUCT_PTR    0x18u
#define OFFSETOF_PCI_DATA_STRUCT_LEN                0x0Au
#define OFFSETOF_PCI_DATA_STRUCT_IMAGE_LEN          0x10u
#define OFFSETOF_PCI_DATA_STRUCT_CODE_TYPE          0x14u
#define OFFSETOF_PCI_DATA_STRUCT_LAST_IMAGE         0x15u
#define OFFSETOF_PCI_DATA_EXT_STRUCT_SUBIMAGE_LEN   0x08u
#define OFFSETOF_PCI_DATA_EXT_STRUCT_LAST_IMAGE     0x0Au
#define PCI_LAST_IMAGE                              0x80u

/* ------------------------------------------- GA102 BAR0 PRI register map */

#define NV_PMC_BOOT_0                   0x000000u
#define NV_PMC_ENABLE                   0x000200u
#define NV_PMC_BOOT_42                  0x000A00u   /* [28:20] = chipset (0x172 GA102) */
#define NV_PMC_BOOT_42_CHIP_ID_SHIFT    20u
#define NV_PMC_BOOT_42_CHIP_ID_MASK     0x1FFu

#define NV_PBUS_VBIOS_SCRATCH_BASE      0x001400u   /* scratch[n] = 0x1400 + n*4       */
#define NV_PBUS_BAR0_WINDOW             0x001700u   /* PRAMIN 1 MB window = off >> 16  */
#define NV_PBUS_BAR1_BLOCK              0x001704u
#define NV_PBUS_BAR2_BLOCK              0x001714u

#define NV_PTIMER_TIME_0                0x009400u   /* ns low 32                       */
#define NV_PTIMER_TIME_1                0x009410u   /* ns high 32                      */

#define NV_THERM_TEMP                   0x020400u   /* pre-Pascal temp register        */
#define NV_THERM_I2CS_SENSOR_00         0x020460u   /* GP100+/GA102 s9.5 temp [13:5]   */
#define NV_THERM_PWM0                   0x0200D0u

#define NV_UFLUSH_FB_FLUSH              0x070000u   /* BAR1 / HDP write flush          */
#define NV_PFB_PRI_MMU_CTRL             0x100C80u
#define NV_PFB_PRI_MMU_LOCAL_MEM_RANGE  0x100CE0u   /* [3:0]=scale [9:4]=mag [30]=ecc  */
#define NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE_LOWER_SCALE_MASK  0xFu
#define NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE_LOWER_MAG_SHIFT   4u
#define NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE_LOWER_MAG_MASK    0x3Fu
#define NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE_ECC_MODE          (1u << 30)
#define NV_PFB_PRI_MMU_WPR2_ADDR_LO     0x1FA824u
#define NV_PFB_PRI_MMU_WPR2_ADDR_HI     0x1FA828u

/* Turing/Ampere VFN & MMU TLB invalidate registers (dev_vm.h / vmmtu102.c) */
#define NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK                 0x00B80F40u
#define NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK_PTR_MASK        0x0FFFFFFFu
#define NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK_MODE_VIRTUAL    0x80000000u
#define NV_VIRTUAL_FUNCTION_PRIV_BIND_STATUS                0x00B80F50u
#define NV_VIRTUAL_FUNCTION_PRIV_MMU_FAULT_STATUS           0x00B83094u
#define NV_PFB_TLB_INV_PDB_LO           0xB830A0u   /* pdb_pa >> 8                     */
#define NV_PFB_TLB_INV_PDB_HI           0xB830A4u
#define NV_PFB_TLB_INV_TRIGGER          0xB830B0u   /* bit 31 trigger/busy, bit 0 ALL  */
#define NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE_PDB_APERTURE_VID_MEM  0u
#define NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE_PDB_APERTURE_SYS_MEM  2u
#define NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE_TRIGGER_TRUE          0x80000000u

/* GSP & SEC2 Falcon/RISC-V bases (ga102.c / falcon/ga102.c) */
#define NV_PGSP_BASE                    0x110000u
#define NV_PSEC_BASE                    0x840000u
#define NV_FLCN_ADDR2_OFF               0x001000u   /* RISC-V/BROM sub-block offset    */

/* Falcon register offsets relative to engine base */
#define NV_FLCN_IRQSCLR                 0x000004u
#define NV_FLCN_IRQSTAT                 0x000008u
#define NV_FLCN_IRQMCLR                 0x000014u
#define NV_FLCN_MAILBOX0                0x000040u
#define NV_FLCN_MAILBOX1                0x000044u
#define NV_FLCN_ITFEN                   0x000048u
#define NV_FLCN_OS                      0x000080u   /* app_version written before boot */
#define NV_FLCN_HWCFG1                  0x000084u
#define NV_FLCN_HWCFG2                  0x0000F4u   /* bit 12 = mem scrubbing, 31=rdy  */
#define NV_FLCN_CPUCTL                  0x000100u   /* bit 1=start, 4=halted, 6=alias  */
#define NV_FLCN_BOOTVEC                 0x000104u
#define NV_FLCN_DMACTL                  0x00010Cu
#define NV_FLCN_DMATRFBASE              0x000110u
#define NV_FLCN_DMATRFMOFFS             0x000114u
#define NV_FLCN_DMATRFCMD               0x000118u   /* bit 1=idle, 2=sec, 4=imem       */
#define NV_FLCN_DMATRFFBOFFS            0x00011Cu
#define NV_FLCN_DMATRFBASE1             0x000128u
#define NV_FLCN_CPUCTL_ALIAS            0x000130u
#define NV_FLCN_SCTL                    0x000240u
#define NV_FLCN_ENGCTL                  0x0003C0u   /* engine reset bit 0              */
#define NV_FLCN_TRANSCFG(i)             (0x000600u + 4u * (i))
#define NV_FLCN_FBIF_CTL                0x000624u
#define NV_FLCN_QUEUE_HEAD(i)           (0x000C00u + 8u * (i)) /* GSP cmdq doorbell    */
#define NV_FLCN_QUEUE_TAIL(i)           (0x000C04u + 8u * (i))

/* GA102 Falcon addr2 (RISC-V / BROM) offsets relative to engine_base + 0x1000 */
#define NV_FLCN2_BROM_PARAADDR          0x000210u   /* dmem_sign offset                */
#define NV_FLCN2_BROM_ENGIDMASK         0x00019Cu   /* engine_id                       */
#define NV_FLCN2_BROM_CURR_UCODE_ID     0x000198u   /* ucode_id                        */
#define NV_FLCN2_BROM_MOD_SEL           0x000180u   /* 1 = PKC RSA-3K                  */
#define NV_FLCN2_RISCV_CPUCTL           0x000388u   /* bit 7 = active                  */
#define NV_FLCN2_BCR_CTRL               0x000668u   /* bit 4=riscv, bit 0=valid        */
#define NV_FUSE_OPT_FPF_NVDEC_UCODE1_VERSION 0x824100u
#define NV_FUSE_OPT_FPF_GSP_UCODE_BASE  0x8241C0u   /* fuse version per ucode_id       */
#define NV_FUSE_OPT_FPF_SEC2_UCODE_BASE 0x824140u

/* Usermode doorbell aperture on GA102 (VFN 0xB80000 + user 0x30000 = 0xBB0000) */
#define NV_USERMODE_BASE                0xBB0000u
#define NV_USERMODE_DOORBELL            (NV_USERMODE_BASE + 0x90u)

/* Display VGA workspace & PRAMIN */
#define NV_PDISP_VGA_WORKSPACE_BASE     0x625F04u
#define NV_PRAMIN_BASE                  0x700000u
#define NV_PRAMIN_SIZE                  0x100000u   /* 1 MB window in BAR0             */
#define NV_PROM_BASE                    0x300000u   /* VBIOS image in BAR0 PROM        */

/* ------------------------------------------- NVIDIA firmware binary headers */

#define NVFW_BIN_MAGIC                  0x000010DEu

typedef struct NvFwBinHdr {
    u32 bin_magic;
    u32 bin_ver;
    u32 bin_size;
    u32 header_offset;
    u32 data_offset;
    u32 data_size;
} NvFwBinHdr;

typedef struct NvFwHsHeaderV2 {
    u32 sig_prod_offset;
    u32 sig_prod_size;
    u32 patch_loc;
    u32 patch_sig;
    u32 meta_data_offset;
    u32 meta_data_size;
    u32 num_sig;
    u32 header_offset;
    u32 header_size;
} NvFwHsHeaderV2;

typedef struct NvFwHsLoadHeaderV2 {
    u32 os_code_offset;
    u32 os_code_size;
    u32 os_data_offset;
    u32 os_data_size;
    u32 num_apps;
    struct {
        u32 offset;
        u32 size;
    } app[1];
} NvFwHsLoadHeaderV2;

typedef struct NvRmRiscvUcodeDesc {
    u32 version;
    u32 bootloader_offset;
    u32 bootloader_size;
    u32 bootloader_param_offset;
    u32 bootloader_param_size;
    u32 riscv_elf_offset;
    u32 riscv_elf_size;
    u32 app_version;
    u32 manifest_offset;
    u32 manifest_size;
    u32 monitor_data_offset;
    u32 monitor_data_size;
    u32 monitor_code_offset;
    u32 monitor_code_size;
    u32 is_monitor_enabled;
    u32 swbrom_code_offset;
    u32 swbrom_code_size;
    u32 swbrom_data_offset;
    u32 swbrom_data_size;
    u32 fb_reserved_size;
    u32 signed_as_code;
} NvRmRiscvUcodeDesc;

/* ------------------------------------------- r535.113.01 GSP-RM ABI structs */

#define NV_GSP_PAGE_SIZE                4096ull
#define NV_GSP_PAGE_SHIFT               12u
#define WPR_ALIGNMENT                   0x20000ull
#define NV_GSP_WPR_META_MAGIC           0xDC3AAE21371A60B3ull
#define NV_GSP_WPR_META_REV             1ull
#define NV_GSP_WPR_META_VERIFIED        0xA0A0A0A0A0A0A0A0ull
#define NV_GSP_HEAP_PER_GB              (2ull << 20)
#define NV_GSP_HEAP_CLIENT_ALLOC        (12ull << 20)
#define NV_GSP_GA102_OS_CARVEOUT        (20ull << 20)
#define NV_GSP_GA102_HEAP_BASE          (8ull << 20)
#define NV_GSP_GA102_HEAP_MIN           (84ull << 20)

#define NV_GSP_RPC_HDR_VERSION          0x03000000u
#define NV_GSP_RPC_SIGNATURE            0x43505256u /* "VRPC" */

/* NV_VGPU_MSG_FUNCTION_* (from rpc_global_enums.h 535.113.01) */
#define NV_RPC_FN_NOP                   0u
#define NV_RPC_FN_ALLOC_ROOT            2u
#define NV_RPC_FN_ALLOC_DEVICE          3u
#define NV_RPC_FN_ALLOC_MEMORY          4u
#define NV_RPC_FN_ALLOC_CHANNEL_DMA     6u
#define NV_RPC_FN_ALLOC_OBJECT          9u
#define NV_RPC_FN_FREE                  10u
#define NV_RPC_FN_UNLOADING_GUEST       47u
#define NV_RPC_FN_GET_GSP_STATIC_INFO   65u
#define NV_RPC_FN_CONTINUATION_RECORD   71u
#define NV_RPC_FN_GSP_SET_SYSTEM_INFO   72u
#define NV_RPC_FN_SET_REGISTRY          73u
#define NV_RPC_FN_GSP_INIT_POST_OBJGPU  74u
#define NV_RPC_FN_GSP_RM_CONTROL        76u
#define NV_RPC_FN_GSP_RM_ALLOC          103u

/* Async GSP events (rpc_global_enums.h 535.113.01: FIRST_EVENT = 0x1000) */
#define NV_RPC_EVT_FIRST_EVENT          0x1000u
#define NV_RPC_EVT_GSP_INIT_DONE        0x1001u
#define NV_RPC_EVT_GSP_RUN_CPU_SEQ      0x1002u
#define NV_RPC_EVT_POST_EVENT           0x1003u
#define NV_RPC_EVT_RC_TRIGGERED         0x1004u
#define NV_RPC_EVT_MMU_FAULT_QUEUED     0x1005u
#define NV_RPC_EVT_OS_ERROR_LOG         0x1006u

/* RM Control command IDs */
#define NVA06F_CTRL_CMD_GPFIFO_SCHEDULE         0xA06F0103u
#define NVA06F_CTRL_CMD_BIND                    0xA06F0104u
#define NVC36F_CTRL_CMD_GPFIFO_GET_SUBMIT_TOKEN 0xC36F0108u
#define NV90F1_CTRL_CMD_VASPACE_COPY_RSVD_PDES  0x90F10106u
#define NV2080_CTRL_CMD_GPU_PROMOTE_CTX         0x2080012Bu
#define NV2080_CTRL_CMD_KGR_GET_CTX_BUFS_INFO   0x20800A32u
#define NV2080_CTRL_CMD_FIFO_GET_INFO           0x20801101u
#define NV2080_CTRL_CMD_FIFO_GET_DEV_INFO_TABLE 0x20801112u
#define NV2080_CTRL_CMD_CE_GET_FAULT_MTHDBUF_SZ 0x20802A08u
#define NV0073_CTRL_CMD_SYS_GET_SUPP            0x00730120u
#define NV0073_CTRL_CMD_SPEC_GET_EDID2          0x00730245u

/* NV2080_ENGINE_TYPE_* (gpu_engine_type.h 535.113.01) */
#define NV_ENG_TYPE_GR0                         1u
#define NV_ENG_TYPE_COPY0                       9u
#define NV_ENG_TYPE_COPY_MAX                    18u

/* Sequencer opcodes (rmgspseq.h) */
#define NV_GSP_SEQ_REG_WRITE            0u
#define NV_GSP_SEQ_REG_MODIFY           1u
#define NV_GSP_SEQ_REG_POLL             2u
#define NV_GSP_SEQ_DELAY_US             3u
#define NV_GSP_SEQ_REG_STORE            4u
#define NV_GSP_SEQ_CORE_RESET           5u
#define NV_GSP_SEQ_CORE_START           6u
#define NV_GSP_SEQ_CORE_WAIT_HALT       7u
#define NV_GSP_SEQ_CORE_RESUME          8u

/* Exact 256-byte GspFwWprMeta (gsp_fw_wpr_meta.h 535.113.01) */
typedef struct NvGspWprMeta {
    u64 magic;
    u64 revision;
    u64 sysmem_radix3_elf;
    u64 size_radix3_elf;
    u64 sysmem_bootloader;
    u64 size_bootloader;
    u64 bl_code_off;
    u64 bl_data_off;
    u64 bl_manifest_off;
    u64 sysmem_signature;
    u64 size_signature;
    u64 gsp_fw_rsvd_start;
    u64 non_wpr_heap_off;
    u64 non_wpr_heap_size;
    u64 gsp_fw_wpr_start;
    u64 gsp_fw_heap_off;
    u64 gsp_fw_heap_size;
    u64 gsp_fw_off;
    u64 boot_bin_off;
    u64 frts_off;
    u64 frts_size;
    u64 gsp_fw_wpr_end;
    u64 fb_size;
    u64 vga_workspace_off;
    u64 vga_workspace_size;
    u64 boot_count;
    u64 partition_rpc_addr;
    u16 partition_rpc_req_off;
    u16 partition_rpc_rep_off;
    u32 elf_code_off;
    u32 elf_data_off;
    u32 elf_code_size;
    u32 elf_data_size;
    u32 ls_ucode_version;
    u8  vf_partition_count;
    u8  padding[7];
    u64 verified;
} NvGspWprMeta;

typedef char nv_gsp_wpr_meta_size_assert[(sizeof(NvGspWprMeta) == 256) ? 1 : -1];

/* LibosMemoryRegionInitArgument (libos_init_args.h) */
#define NV_LIBOS_KIND_CONTIG            1u
#define NV_LIBOS_KIND_RADIX3            2u
#define NV_LIBOS_LOC_SYSMEM             1u
#define NV_LIBOS_LOC_FB                 2u

typedef struct NvLibosRegionArg {
    u64 id8;
    u64 pa;
    u64 size;
    u8  kind;
    u8  loc;
    u8  pad[6];
} NvLibosRegionArg;

typedef struct NvGspArgsCached {
    u64 shared_mem_pa;
    u32 pte_count;
    u32 pad0;
    u64 cmdq_off;
    u64 statq_off;
    u64 lockless_cmdq_off;
    u64 lockless_statq_off;
    u32 sr_old_level;
    u32 sr_flags;
    u8  sr_in_pm;
    u8  pad1[3];
    u32 gpu_instance;
    u64 prof_pa;
    u64 prof_size;
} NvGspArgsCached;

/* Shared command/status queue headers (msgq_priv.h) */
typedef struct NvMsgqTxHdr {
    u32 version;
    u32 size;
    u32 msg_size;
    u32 msg_count;
    u32 write_ptr;
    u32 flags;
    u32 rx_hdr_off;
    u32 entry_off;
} NvMsgqTxHdr;

typedef struct NvMsgqRxHdr {
    u32 read_ptr;
} NvMsgqRxHdr;

typedef struct NvGspMsgHdr {
    u8  auth_tag[16];
    u8  aad[16];
    u32 checksum;
    u32 sequence;
    u32 elem_count;
    u32 pad;
} NvGspMsgHdr;

typedef struct NvGspRpcHdr {
    u32 header_version;
    u32 signature;
    u32 length;
    u32 function;
    u32 rpc_result;
    u32 rpc_result_private;
    u32 sequence;
    u32 spare;
} NvGspRpcHdr;

typedef char nv_gsp_msg_hdr_assert[(sizeof(NvGspMsgHdr) == 48) ? 1 : -1];
typedef char nv_gsp_rpc_hdr_assert[(sizeof(NvGspRpcHdr) == 32) ? 1 : -1];

/* ------------------------------------------- 5-level GA102 GMMU (Version 2) */
/* Virtual address split (49-bit VA space, matches vmmgp100.c / vmmtu102.c):
 *   PD3: bits [48:47] ->   4 entries x  8 B (32 B in 4 KB page)
 *   PD2: bits [46:38] -> 512 entries x  8 B (4 KB page)
 *   PD1: bits [37:29] -> 512 entries x  8 B (4 KB page)
 *   PD0: bits [28:21] -> 256 entries x 16 B (4 KB page: [0]=64K LPT, [1]=4K SPT)
 *   PT4K:bits [20:12] -> 512 entries x  8 B (4 KB page)
 */
#define NV_GMMU_PAGE_SIZE               4096ull
#define NV_GMMU_VA_LIMIT                (1ull << 49)

/* PDE / PTE bitfields (vmmgp100.c) */
#define NV_PTE_VALID                    (1ull << 0)
#define NV_PTE_APER_VRAM                (0ull << 1)
#define NV_PTE_APER_SYS_COH             (2ull << 1)
#define NV_PTE_APER_SYS_NCOH            (3ull << 1)
#define NV_PTE_VOLATILE                 (1ull << 3)
#define NV_PTE_PRIV                     (1ull << 5)
#define NV_PTE_RO                       (1ull << 6)
#define NV_PTE_ATOMIC_DISABLE           (1ull << 7)
#define NV_PTE_ADDR_SHIFT               4u          /* phys[47:12] -> bits [43:8] */
#define NV_PTE_KIND_SHIFT               56u         /* bits [63:56] = PTE kind    */
#define NV_MMU_PTE_KIND_GENERIC_MEMORY  0x06u
#define NV_MMU_VER2_PDE_ADDRESS_SYS_SHIFT 8

#define NV_PDE_APER_VRAM                (1ull << 1)
#define NV_PDE_APER_SYS_COH             (2ull << 1)
#define NV_PDE_APER_SYS_NCOH            (3ull << 1)
#define NV_PDE_VOLATILE                 (1ull << 3)

/* Internal kernel-only VM flag (never accepted from Ring-3 syscalls). */
#define NV_VM_FLAG_PRIV                 (1u << 16)

/* 512 MB server-reserved PDE window for NV90F1_CTRL_CMD_VASPACE_COPY_RSVD_PDES.
 * Strictly below NVK's 4 GB heap start (NVKMD_PETRA_HEAP_START = 1<<32). */
#define NV_VM_RSVD_GVA_BASE             0x0000000020000000ull
#define NV_VM_RSVD_GVA_END              0x0000000040000000ull

#define NV_VM_MAX_TABLES                8192
#define NV_VM_HASH_BUCKETS              512

typedef struct NvGmmuTable {
    u64 *cpu;
    u64  pa;                                    /* host PA (SYS_COH) or VRAM off   */
    i16  next_hash;                             /* next table index in hash bucket */
    u8   is_vram;                               /* 1 = backed by g_nv_vram_vis     */
    u8   pad;
} NvGmmuTable;

typedef struct NvGmmuVm {
    int          active;
    int          pd3_in_vram;                   /* 1 = PD3/PD2[0]/PD1[0] in VRAM   */
    u32          rm_vaspace_handle;
    NvGmmuTable  pd3;                           /* root PDB (49-bit VA)            */
    u64          pd2_0_pa;                      /* pre-created PD2[0] VRAM offset  */
    u64          pd1_0_pa;                      /* pre-created PD1[0] VRAM offset  */
    NvGmmuTable *tables;                        /* tracked sub-tables for cleanup  */
    i16         *hash_head;                     /* O(1) PA->CPU hash buckets       */
    u32          ntables;
    u32          cap_tables;
    u64          mapped_pages;
} NvGmmuVm;

/* ------------------------------------------- VRAM allocator */

#define NV_VRAM_MAX_EXTENTS             4096

typedef struct NvVramExtent {
    u64 off;
    u64 size;
} NvVramExtent;

typedef struct NvVramAlloc {
    u64          base;
    u64          limit;
    u64          total;
    u64          used_bytes;
    u32          count;
    u32          pad;
    NvVramExtent exts[NV_VRAM_MAX_EXTENTS];
} NvVramAlloc;

/* ------------------------------------------- GPFIFO channels & Ring-3 contexts */

#define NV_MAX_CTXS                     8
#define NV_MAX_PROC_CTXS                4
#define NV_MAX_PROC_PINS                16384u
#define NV_MAX_PROC_PIN_PAGES           (524288ull) /* 2 GB max pinned host RAM per process */
#define NV_MAX_CHANS_PER_CTX            8
#define NV_MAX_CTX_VRAM                 8192
#define NV_MAX_CTX_VMAPS                2048
#define NV_MAX_CTX_VMMAPS               65536
#define NV_GPFIFO_ENTRIES               2048u   /* 16 KB GPFIFO ring per channel   */
#define NV_GPFIFO_PAGES                 4u
#define NV_GPFIFO_MASK                  (NV_GPFIFO_ENTRIES - 1u)
#define NV_SEM_PUSH_DWORDS              16u     /* 64 B per kernel semaphore push  */
#define NV_SEM_PUSH_SLOTS               512u    /* 32 KB = 512 in-flight submits   */
#define NV_SEM_PUSH_PAGES               8u
#define NV_GPFIFO_VA_LIMIT              (1ull << 40) /* 40-bit GPFIFO entry limit  */
#define NV_CHAN_PRIV_GVA_BASE           0x000000FF00000000ull
#define NV_CHAN_PRIV_GVA_END            0x0000010000000000ull
#define NV_GR_CTX_GVA_BASE              0x000000FF10000000ull
#define NV_GR_CTX_GVA_STRIDE            0x0000000010000000ull /* 256 MB per channel */
#define NV_GR_MAX_CTXBUFS               9u

/* GPFIFO method packet helpers (clc56f.h) */
#define NV_GP_ENTRY0_ADDR_MASK          0xFFFFFFFCu
#define NV_GP_ENTRY1_GET_HI_MASK        0x000000FFu
#define NV_GP_ENTRY1_LEN_SHIFT          10u
#define NVC56F_GP_ENTRY1_LENGTH_MASK    0x1FFFFFu
#define NV_GP_ENTRY1_SYNC               (1u << 31)
#define NV_GP_ENTRY1_NO_PREFETCH        (1u << 31)

/* USERD GPGet / GPPut offsets (AMPERE_CHANNEL_GPFIFO_A / VoltaUserD) */
#define NV_USERD_GPGET_DW               (0x88u >> 2)
#define NV_USERD_GPPUT_DW               (0x8Cu >> 2)

/* Channel instance block PDB offsets & bits (dev_ram.h / gp100_vmm_join) */
#define NV_INST_PDB_LO_QW               (0x200u >> 3)
#define NV_INST_PDB_LIMIT_QW            (0x208u >> 3)
#define NV_RAMIN_PAGE_DIR_BASE_TARGET_VID_MEM           0ull
#define NV_RAMIN_PAGE_DIR_BASE_TARGET_SYS_MEM_COHERENT  2ull
#define NV_RAMIN_PAGE_DIR_BASE_VOL_TRUE                 (1ull << 2)
#define NV_RAMIN_USE_NEW_PT_FORMAT_TRUE                 (1ull << 10)
#define NV_RAMIN_BIG_PAGE_SIZE_64KB                     (1ull << 11)
#define NV_RAMFC_SIZE_VAL                               0x200u

/* RM channel allocation flags & memory descriptor enums (535.113.01) */
#define NVOS04_FLAGS_PRIVILEGED_CHANNEL_TRUE            (1u << 5)
#define NVOS04_FLAGS_USERD_INDEX_SHIFT                  8u
#define NVOS04_FLAGS_USERD_PAGE_SHIFT                   12u
#define NVOS04_FLAGS_USERD_PAGE_MASK                    0x1FFu
#define NVOS04_FLAGS_USERD_PAGE_FIXED                   (1u << 21)
#define ADDR_SYSMEM                                     1u
#define ADDR_FBMEM                                      2u
#define NV_MEMORY_CACHED                                0u
#define NV_MEMORY_UNCACHED                              1u
#define NVB0B5_ALLOCATION_PARAMETERS_VERSION_1          1u

/* Pushbuffer method header: INCR (type=1), subchannel, dword count, byte_off>>2 */
#define NV_MTHD_INCR(subch, mthd, cnt) \
    ((2u << 28) | (((u32)(cnt) & 0x1FFFu) << 16) | (((u32)(subch) & 7u) << 13) | (((u32)(mthd) >> 2) & 0xFFFu))

/* AMPERE_CHANNEL_GPFIFO_A (0xC56F) methods */
#define NVC56F_SET_OBJECT               0x0000u
#define NVC56F_SEM_ADDR_LO              0x005Cu
#define NVC56F_SEM_ADDR_HI              0x0060u
#define NVC56F_SEM_PAYLOAD_LO           0x0064u
#define NVC56F_SEM_PAYLOAD_HI           0x0068u
#define NVC56F_SEM_EXECUTE              0x006Cu
#define NVC56F_SEM_EXEC_RELEASE_WFI     (0x00000001u | (1u << 12) | (1u << 20) | (1u << 24))

/* AMPERE_DMA_COPY_B (0xC7B5) linear copy methods (clc7b5.h) */
#define NVC7B5_SUBCH                    4u
#define NVC7B5_OFFSET_IN_UPPER          0x0400u
#define NVC7B5_OFFSET_IN_LOWER          0x0404u
#define NVC7B5_OFFSET_OUT_UPPER         0x0408u
#define NVC7B5_OFFSET_OUT_LOWER         0x040Cu
#define NVC7B5_PITCH_IN                 0x0410u
#define NVC7B5_PITCH_OUT                0x0414u
#define NVC7B5_LINE_LENGTH_IN           0x0418u
#define NVC7B5_LINE_COUNT               0x041Cu
#define NVC7B5_LAUNCH_DMA               0x0300u
#define NVC7B5_LAUNCH_DMA_LINEAR        0x00000182u /* DATA_TRANSFER=NON_PIPELINED|SRC/DST_PITCH */
#define NVC7B5_LAUNCH_DMA_MULTI_LINE    0x00000200u /* MULTI_LINE_ENABLE_TRUE */
#define NVC7B5_LAUNCH_DMA_FILL_CONST    0x00000586u /* NON_PIPELINED|FLUSH|SRC/DST_PITCH|REMAP_ENABLE */
#define NVC7B5_SET_REMAP_CONST_A        0x0700u
#define NVC7B5_SET_REMAP_COMPONENTS     0x0708u
#define NVC7B5_REMAP_CONST_A_4B         0x00034444u /* DST_X/Y/Z/W=CONST_A, COMP_SIZE=4B, 1->1 */

typedef struct NvGrChanBuf {
    u64 vram_off;
    u64 gpu_va;
    u64 npages;
    u8  owned;                                  /* 1 = per-channel VRAM alloc      */
    u8  visible;                                /* 1 = g_nv_vram_vis, 0 = hi       */
    u8  mapped;                                 /* 1 = mapped in context GMMU      */
    u8  pad;
} NvGrChanBuf;

typedef struct NvChannel {
    int  used;
    int  dying;
    int  inst_in_vram;                          /* 1 = inst & userd in g_nv_vram_vis */
    u32  gen;                                   /* per-channel generation across reuse */
    u32  chid;                                  /* hardware/simulated channel ID   */
    u32  runlist_id;
    u32  engine_mask;
    u32  rm_chan_handle;
    u32  rm_obj_handles[5];                     /* 3D, Compute, I2M, 2D, Copy      */
    u32  doorbell_token;                        /* (runlist_id << 16) | chid       */
    /* Coherent host-RAM / BAR1-VRAM backing pages */
    u64 *gpfifo_cpu;                            /* 16 KB GPFIFO ring (2048 entries) */
    u64  gpfifo_pa;
    u64  gpfifo_gva;                            /* mapped in context GMMU          */
    u32 *userd_cpu;                             /* 4 KB USERD page (GPGet/GPPut)   */
    u64  userd_pa;
    u64 *inst_cpu;                              /* 4 KB channel instance block     */
    u64  inst_pa;
    u8  *mthdbuf_cpu;                           /* method buffer for GSP-RM        */
    u64  mthdbuf_pa;
    u64  mthdbuf_pages;
    u32  mthdbuf_size;
    u32 *sem_push_cpu;                          /* 32 KB kernel fence-release push */
    u64  sem_push_pa;
    u64  sem_push_gva;
    u64 *fence_cpu;                             /* 4 KB coherent fence page        */
    u64  fence_pa;
    u64  fence_gva;
    u64  fence_uva;                             /* user RO mapping (if mapped)     */
    u32  gr_buf_count;
    NvGrChanBuf gr_bufs[NV_GR_MAX_CTXBUFS];
    u32  gp_put;
    u64  last_fence;
    int  failed;
} NvChannel;

typedef struct NvCtxVram {
    int used;
    int visible;
    u8  presented;
    u8  pte_kind;
    u64 vram_off;
    u64 size;
} NvCtxVram;

typedef struct NvCtxVmap {
    int used;
    u64 vram_off;
    u64 user_va;
    u64 npages;
} NvCtxVmap;

typedef struct NvCtxVmMap {
    u8  used;
    u8  is_user;
    u8  pte_kind;
    u8  pad;
    int pin_id;
    u64 gpu_va;
    u64 vram_off;
    u64 npages;
} NvCtxVmMap;

typedef struct NvCtx {
    int              used;
    int              live;
    int              dying;
    int              quar_sticky;
    int              tlb_dirty;
    u32              gen;
    u32              chan_gen;
    u32              pid;
    u32              pin_count;
    u32              vmmap_count;
    u64              pinned_pages;
    struct Process  *owner;
    u32              rm_client;
    u32              rm_device;
    u32              rm_subdevice;
    NvGmmuVm         vm;
    NvChannel        chans[NV_MAX_CHANS_PER_CTX];
    NvCtxVram       *vrams;
    NvCtxVmap       *vmaps;
    NvCtxVmMap      *vmmaps;
    PetraNvFaultAbi  last_fault;
} NvCtx;

/* ------------------------------------------- Global driver state */

typedef struct NvDmaBuf {
    void *cpu;
    u64   pa;
    u64   npages;
    u64   size;
} NvDmaBuf;

typedef struct NvGspState {
    int         attempted;
    int         running;
    int         fw_loaded;
    u32         app_version;
    u32         cmdq_seq;
    u32         rpc_seq;
    u32         cmdq_wptr_shadow;
    u32         msgq_rptr_shadow;
    u64         fw_elf_bytes;                   /* unrounded .fwimage byte size    */
    u64         fw_bl_bytes;                    /* unrounded bootloader byte size  */
    /* Firmware & metadata DMA buffers */
    NvDmaBuf    fw_elf;                         /* .fwimage (38 MB)                */
    NvDmaBuf    fw_sig;                         /* .fwsignature_ga10x (4 KB)       */
    NvDmaBuf    fw_bl;                          /* bootloader-535.113.01.bin       */
    NvDmaBuf    booter_load;
    NvDmaBuf    booter_unload;
    u32         bl_code_off, bl_data_off, bl_manifest_off;
    /* Radix-3 page table for fw_elf */
    NvDmaBuf    rx3_lvl0;
    NvDmaBuf    rx3_lvl1;
    NvDmaBuf    rx3_lvl2;
    /* LibOS init args, logging, RM args, WPR2 metadata, shared cmdq/msgq */
    NvDmaBuf    libos;
    NvDmaBuf    loginit;
    NvDmaBuf    logintr;
    NvDmaBuf    logrm;
    NvDmaBuf    rmargs;
    NvDmaBuf    wpr_meta;
    NvDmaBuf    shm;
    volatile u32 *cmdq_wptr;
    volatile u32 *cmdq_rptr;
    volatile u32 *msgq_wptr;
    volatile u32 *msgq_rptr;
    u8         *cmdq_base;
    u8         *msgq_base;
    u32         q_cnt;
    /* FB carveout layout computed for GspFwWprMeta */
    u64         fb_size;
    u64         vga_ws_off, vga_ws_size;
    u64         wpr2_frts_off, wpr2_frts_size;
    u64         wpr2_boot_off, wpr2_boot_size;
    u64         wpr2_elf_off, wpr2_elf_size;
    u64         wpr2_heap_off, wpr2_heap_size;
    u64         wpr2_start, wpr2_end;
    u64         non_wpr_heap_off, non_wpr_heap_size;
    /* Static info parsed from GET_GSP_STATIC_INFO */
    u32         sm_count, gpc_count, tpc_count, l2_cache_size;
    u32         max_warps_per_sm, fb_bus_width;
    u32         h_internal_client, h_internal_device, h_internal_subdev;
    int         bar1_mapped;
    u64         bar1_old_pd3;
    NvDmaBuf    bar1_pd2, bar1_pd1, bar1_pd0;
    u64         bar1_pde_base, bar2_pde_base;
    /* Host RM root client/device/subdevice & FIFO/GR runtime info */
    u32         rm_root, rm_dev, rm_subdev;
    u32         next_handle;
    u32         next_chid;
    u32         userd_page_bmp[8];              /* 256 recyclable USERD pages -> chid = page*8 */
    u32         mthdbuf_size;
    u32         gr_runlist;
    u32         async_ce_runlist;
    u32         gr_doorbell;
    u32         async_ce_doorbell;
    u32         gr_ce_engine;
    u32         async_ce_engine;
    int         engines_probed;
    char        status_msg[96];
} NvGspState;

/* Shared driver globals (defined in nvgpu.c / nvgpu_gsp.c / nvgpu_syscall.c) */
extern NvGpuInfo    g_nv_info;
extern int          g_nv_probed;
extern int          g_nv_found;
extern int          g_nv_quiesced;
extern volatile u32 *g_nv_bar0;
extern volatile u8  *g_nv_bar1;
extern u64           g_nv_bar1_map_size;
extern volatile u8  *g_nv_bar3;

static inline int nv_span_ok(u64 off, u64 len, u64 cap)
{
    return off <= cap && len <= cap - off;
}
extern NvGspState   g_nv_gsp;
extern NvVramAlloc *g_nv_vram_vis;
extern NvVramAlloc *g_nv_vram_hi;
extern KMutex       g_nv_mtx;
extern NvCtx       *g_nv_ctxs[NV_MAX_CTXS];

/* BAR0 MMIO & DMA helpers (nvgpu.c) */
u32  nv_rd32(u32 reg);
void nv_wr32(u32 reg, u32 val);
void nv_mask32(u32 reg, u32 mask, u32 val);
void nv_fb_flush(void);
int  nv_dma_alloc(NvDmaBuf *b, u64 size);
void nv_dma_free(NvDmaBuf *b);
int  nv_vram_alloc_init(NvVramAlloc *a, u64 base, u64 limit);
u64  nv_vram_alloc_blk(NvVramAlloc *a, u64 size, u64 align);
void nv_vram_free_blk(NvVramAlloc *a, u64 off);
int  nv_fw_parse_bin(const u8 *data, u64 size, NvFwBinHdr *out);
int  nv_fw_find_elf64_section(const u8 *elf, u64 elf_size, const char *sec_name,
                              const u8 **out_ptr, u64 *out_size);
int  nv_vbios_read(u8 *buf, u32 cap, u32 *out_size);

/* GSP-RM internal API (nvgpu_gsp.c) */
int  nvgpu_gsp_boot(void);
void nvgpu_gsp_shutdown(void);
void nvgpu_gsp_poll_events(void);
void nvgpu_destroy_all_ctxs(void);
int  nvgpu_destroy_all_ctxs_timeout(u32 timeout_ms);
int  nvgpu_gsp_build_radix3(const NvDmaBuf *src, NvDmaBuf *lvl0, NvDmaBuf *lvl1, NvDmaBuf *lvl2);
void nvgpu_gsp_calc_fb_layout(NvGspState *g, u64 fb_size, u64 vga_ws_off);
u32  nvgpu_gsp_msg_checksum(const void *buf, u32 bytes);
int  nvgpu_gsp_rpc_call(u32 fn, const void *req, u32 req_len, void *rep, u32 rep_cap, u32 *rep_len);
int  nvgpu_gsp_rm_alloc(u32 h_client, u32 h_parent, u32 h_obj, u32 cls, const void *params, u32 plen);
int  nvgpu_gsp_rm_alloc_io(u32 h_client, u32 h_parent, u32 h_obj, u32 cls, void *params, u32 plen);
int  nvgpu_gsp_rm_ctrl(u32 h_client, u32 h_obj, u32 cmd, void *params, u32 plen);
int  nvgpu_gsp_rm_free(u32 h_client, u32 h_parent, u32 h_obj);

/* 5-level GMMU VM API (nvgpu_vm.c) */
int  nvgpu_vm_init(NvGmmuVm *vm, u32 rm_vaspace_handle);
int  nvgpu_vm_init_ex(NvGmmuVm *vm, u32 rm_vaspace_handle, int vram_root);
void nvgpu_vm_destroy(NvGmmuVm *vm);
int  nvgpu_vm_map_vram(NvGmmuVm *vm, u64 gpu_va, u64 vram_off, u64 npages, u8 pte_kind, u32 flags);
int  nvgpu_vm_map_sysmem(NvGmmuVm *vm, u64 gpu_va, const u64 *phys_pages, u64 npages, u8 pte_kind, u32 flags);
int  nvgpu_vm_map_user(NvGmmuVm *vm, u64 gpu_va, u64 *as, u64 user_va, u64 npages, u8 pte_kind, u32 flags);
int  nvgpu_vm_unmap(NvGmmuVm *vm, u64 gpu_va, u64 npages);
int  nvgpu_vm_unmap_ex(NvGmmuVm *vm, u64 gpu_va, u64 npages, u64 *cleared_out);
int  nvgpu_vm_lookup(const NvGmmuVm *vm, u64 gpu_va, u64 *pte_out);
int  nvgpu_vm_range_valid(const NvGmmuVm *vm, u64 p0, u64 p1, u64 *bad_va_out, u64 *bad_pte_out);
int  nvgpu_vm_flush_tlb(const NvGmmuVm *vm);

/* RM context / VASpace / Golden GR context API (nvgpu_gr.c) */
int  nvgpu_rm_ctx_alloc(NvCtx *c);
void nvgpu_rm_ctx_free(NvCtx *c);
void nvgpu_fifo_discover_engines(void);
u32  nvgpu_fifo_query_mthdbuf_size(void);
int  nvgpu_gr_init_golden(void);
void nvgpu_gr_shutdown(void);
int  nvgpu_gr_promote_channel(NvCtx *c, NvChannel *ch, u32 slot);
void nvgpu_gr_free_channel(NvCtx *c, NvChannel *ch);

/* GPFIFO & Channel API (nvgpu_fifo.c) */
int  nvgpu_chan_create(NvCtx *c, NvChannel *ch, u32 chid, u32 engine_mask);
void nvgpu_chan_destroy(NvCtx *c, NvChannel *ch);
int  nvgpu_chan_has_room(const NvChannel *ch, u32 count);
int  nvgpu_chan_submit(NvCtx *c, NvChannel *ch, const PetraNvPushAbi *pushes, u32 count, u64 *out_fence);
int  nvgpu_chan_wait(NvChannel *ch, u64 fence, u32 timeout_ms);
u32  nvgpu_build_dma_copy_push(u32 *out_dw, u64 src_va, u64 dst_va, u32 bytes);
u32  nvgpu_build_dma_fill_push(u32 *out_dw, u64 dst_va, u64 bytes, u32 fill_val);
void nvgpu_build_sem_release_push(u32 *out_dw, u64 sem_gva, u64 fence_val);
int  nvgpu_vram_zero_ce(u64 vram_off, u64 size);
void nvgpu_vram_scrub_shutdown(void);

/* Internal compositor & display helpers (nvgpu_comp.c / nvgpu_display.c) */
void nvgpu_comp_shutdown(void);
u64  nvgpu_comp_map_wsi(void *ctx, u64 vram_off, u64 bytes);
void nvgpu_comp_unmap_wsi(void *ctx, u64 vram_off, u64 size);
u64  nvgpu_disp_gop_vram_off(void);
int  nvgpu_disp_gop_found(void);
u32  nvgpu_disp_head_id(void);
void nvgpu_disp_note_flip(u32 log_w, u32 log_h);

/* Syscall declarations */
#define NV_W32_DECL(f) u64 f(u64 *a);
PETRANV_LIST(NV_W32_DECL)
#undef NV_W32_DECL

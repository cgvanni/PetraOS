/* nvgpu.h -- NVIDIA GeForce RTX 3080 / Ampere (GA102) GPU driver public header.
 *
 * Covers PCIe discovery, signed r535.113.01 GSP-RM bring-up (FWSEC-FRTS,
 * SEC2 HS booter_load/unload, RISC-V LibOS cmdq/msgq RPC), 5-level GMMU
 * virtual memory, GPFIFO channels with host-RAM semaphore fences, NVDisplay
 * modesetting/flips, and Ring-3 petranv.dll syscalls (64-bit & 32-bit WoW64).
 */
#pragma once
#include "disk.h"
#include "gpudev.h"
#include "petranv_abi.h"

struct Process;

#ifndef NVGPU_DIAG
#define NVGPU_DIAG 1
#endif

#define PCI_VENDOR_NVIDIA 0x10DEu

/* Ampere GA102 / GA104 / GA106 PCI Device IDs */
#define PCI_DEV_NV_RTX3090_TI  0x2203u
#define PCI_DEV_NV_RTX3090     0x2204u
#define PCI_DEV_NV_RTX3080_10G 0x2206u
#define PCI_DEV_NV_RTX3080_TI  0x2208u
#define PCI_DEV_NV_RTX3080_12G 0x220Au
#define PCI_DEV_NV_RTX3080_LHR 0x2216u
#define PCI_DEV_NV_RTX_A6000   0x2230u
#define PCI_DEV_NV_RTX_A5000   0x2231u
#define PCI_DEV_NV_RTX_A4500   0x2232u
#define PCI_DEV_NV_RTX3070_TI  0x2482u
#define PCI_DEV_NV_RTX3070     0x2484u
#define PCI_DEV_NV_RTX3060_TI  0x2486u
#define PCI_DEV_NV_RTX3070_LHR 0x2488u
#define PCI_DEV_NV_RTX3060_TIL 0x2489u
#define PCI_DEV_NV_RTX_A4000   0x24B0u
#define PCI_DEV_NV_RTX3060     0x2503u
#define PCI_DEV_NV_RTX3060_LHR 0x2504u

/* Ampere hardware class IDs (verified from Mesa src/nouveau/headers/nvidia/classes) */
#define NV_CLS_ROOT         0x00000000u /* NV01_ROOT                        */
#define NV_CLS_DEVICE       0x00000080u /* NV01_DEVICE_0                    */
#define NV_CLS_SUBDEVICE    0x00002080u /* NV20_SUBDEVICE_0                 */
#define NV_CLS_VASPACE_A    0x000090F1u /* FERMI_VASPACE_A                  */
#define NV_CLS_TWOD_A       0x0000902Du /* FERMI_TWOD_A                     */
#define NV_CLS_I2M_B        0x0000A140u /* KEPLER_INLINE_TO_MEMORY_B        */
#define NV_CLS_GPFIFO_A     0x0000C56Fu /* AMPERE_CHANNEL_GPFIFO_A          */
#define NV_CLS_GA102_DISP   0x0000C670u /* NVC670_DISPLAY                   */
#define NV_CLS_DISP_CORE    0x0000C67Du /* NVC67D_CORE_CHANNEL_DMA          */
#define NV_CLS_DISP_WIN     0x0000C67Eu /* NVC67E_WINDOW_CHANNEL_DMA        */
#define NV_CLS_DISP_WIN_IMM 0x0000C67Fu /* NVC67F_WINDOW_IMM_CHANNEL_DMA    */
#define NV_CLS_AMPERE_B     0x0000C797u /* AMPERE_B (3D)                    */
#define NV_CLS_DMA_COPY_B   0x0000C7B5u /* AMPERE_DMA_COPY_B (CE)           */
#define NV_CLS_COMPUTE_B    0x0000C7C0u /* AMPERE_COMPUTE_B                 */

/* NVIDIA GPU probe summary (read-only discovery, safe during early boot) */
typedef struct NvGpuInfo {
    int present;
    int is_ga102;
    int is_ampere;
    int is_supported;
    u16 vendor, device, rev;
    u8 bus, dev, func;
    u32 chipset; /* e.g. 0x172 (GA102)               */
    u32 pcie_gen, pcie_width;
    int has_rebar;
    u32 rebar_cur_mb;
    u64 bar0_pa, bar0_size; /* 16 MB PRI MMIO                   */
    u64 bar1_pa, bar1_size; /* VRAM aperture (256 MB or ReBAR)  */
    u64 bar3_pa, bar3_size; /* 32 MB RAMIN aperture             */
    u64 vram_size;          /* total physical VRAM bytes        */
    char name[64];
} NvGpuInfo;

/* Core lifecycle and diagnostics */
int nvgpu_probe(NvGpuInfo *out);
int nvgpu_is_supported(void);
int nvgpu_init(void);
int nvgpu_is_live(void);
int nvgpu_has_nvk_icd(void);
int nvgpu_has_active_ctx(void);
int nvgpu_has_quarantined_ctx(void);
void nvgpu_proc_exit(struct Process *p);
int nvgpu_proc_is_quarantined(struct Process *p);
int nvgpu_kexec_quiesce(u32 timeout_ms);
u32 nvgpu_read_temp_c(void);
u64 nvgpu_read_ptimer_ns(void);
int nvgpu_query_mem_stat(void *out_abi);

/* Display & modesetting hooks */
int nvgpu_disp_init(void);
int nvgpu_disp_is_active(void);
u32 nvgpu_disp_hz(void);
int nvgpu_disp_get_rates(u32 *out_rates, int max_rates);
void nvgpu_disp_get_info(char *mon_out, usize mon_cap, char *link_out, usize link_cap, u32 *nat_w,
                         u32 *nat_h, u32 *nat_hz);
void nvgpu_disp_get_boot_mode(u32 *width_out, u32 *height_out, u32 *hz_out);
void nvgpu_disp_get_live_mode(u32 *width_out, u32 *height_out, u32 *hz_out);
void nvgpu_disp_list_modes(void);
int nvgpu_disp_set_refresh(u32 hz);
int nvgpu_disp_revert_timing(void);
void nvgpu_disp_restore_gop(void);
void nvgpu_disp_status(char *buf, usize cap);
int nvgpu_disp_flip(u64 vram_off, u32 width, u32 height, u32 pitch_bytes, int vsync);

/* GPU-native 2D/CE desktop compositor hooks (nvgpu_comp.c) */
int nvgpu_comp_init(u32 *back_px, u32 width, u32 height, u32 pitch, const GpuDispLuts *luts);
int nvgpu_comp_is_active(void);
void nvgpu_comp_get_logical_size(u32 *width_out, u32 *height_out);
int nvgpu_comp_set_viewport(u32 w, u32 h, const u32 *wall_px, u32 wall_pitch);
u64 nvgpu_comp_wallpaper_mc(void);
u64 nvgpu_comp_win_alloc(u64 bytes);
void nvgpu_comp_win_free(u64 vram_mc, u64 bytes);
int nvgpu_comp_win_upload(u64 dst_mc, const u32 *src_px, u32 pitch_px, u32 y0, u32 y1);
int nvgpu_comp_gfx_fence_done(u64 fence);
int nvgpu_comp_gfx_fence_wait_us(u64 fence, u32 max_us);
u64 nvgpu_comp_geom_gen(void);
void nvgpu_comp_bump_geom_gen(void);
int nvgpu_comp_compose(const GpuCompOp *ops, int nops, u64 expected_geom_gen);
int nvgpu_comp_wait_comp(u32 timeout_ms);
int nvgpu_comp_readback_front(u32 *dst_px, u64 dst_bytes);
int nvgpu_comp_flip(void);
int nvgpu_comp_flip_pending(void);
int nvgpu_comp_wait_flip(u32 timeout_ms);
void nvgpu_comp_restore_gop_sync(void);

/* Shell commands & self-test */
int nvgpu_cmd_reads_only(const char *arg);
void nvgpu_cmd(const char *arg);
int nvgpu_selftest(void);

/* Built-in petranv.dll Ring-3 syscall list */
#define PETRANV_LIST(X)      \
    X(PetraNvGetInfo)        \
    X(PetraNvQueryMem)       \
    X(PetraNvCreateContext)  \
    X(PetraNvDestroyContext) \
    X(PetraNvAllocVram)      \
    X(PetraNvFreeVram)       \
    X(PetraNvMapVram)        \
    X(PetraNvUnmapVram)      \
    X(PetraNvVmMapVram)      \
    X(PetraNvVmMapUser)      \
    X(PetraNvVmUnmap)        \
    X(PetraNvCreateChannel)  \
    X(PetraNvDestroyChannel) \
    X(PetraNvSubmitPush)     \
    X(PetraNvWaitFence)      \
    X(PetraNvMapFence)       \
    X(PetraNvQueryFault)     \
    X(PetraNvPresentWindow)

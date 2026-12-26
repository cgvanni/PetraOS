/* petranv_abi.h -- shared Ring-0 / Ring-3 ABI for petranv.dll (NVIDIA Ampere GA102).
 *
 * Self-contained fixed-width ABI shared by kernel/gpu/nvgpu*.c and user/nvk_petra/.
 * No CRT headers required; compiles identically on x64 and x86 (WoW64).
 */
#ifndef PETRA_NV_ABI_H
#define PETRA_NV_ABI_H

typedef unsigned char       petranv_u8;
typedef unsigned short      petranv_u16;
typedef unsigned int        petranv_u32;
typedef unsigned long long  petranv_u64;

/* Allocation flags for PetraNvAllocVram */
#define PETRANV_ALLOC_VRAM_VIS      (1u << 0)   /* CPU-visible BAR1 aperture        */
#define PETRANV_ALLOC_ZERO          (1u << 1)   /* Zero-initialize on allocation    */

/* Virtual mapping flags for PetraNvVmMapVram / PetraNvVmMapUser */
#define PETRANV_VM_WRITE            (1u << 0)   /* Writable by GPU                  */
#define PETRANV_VM_COHERENT         (1u << 1)   /* Sysmem snooped/coherent          */
#define PETRANV_VM_VOLATILE         (1u << 2)   /* Bypass GPU L2 cache (VOL bit)    */
#define PETRANV_VM_SPARSE           (1u << 3)   /* Sparse/PRT soft-fault PTE        */
#define PETRANV_VM_NO_ATOMICS       (1u << 4)   /* Disable GPU atomic ops           */

/* Engine mask bits for PetraNvCreateChannel (matches nvkmd_engines) */
#define PETRANV_ENGINE_COPY         (1u << 0)   /* AMPERE_DMA_COPY_B (0xC7B5)       */
#define PETRANV_ENGINE_2D           (1u << 1)   /* FERMI_TWOD_A      (0x902D)       */
#define PETRANV_ENGINE_3D           (1u << 2)   /* AMPERE_B          (0xC797)       */
#define PETRANV_ENGINE_I2M          (1u << 3)   /* KEPLER_INLINE_TO_MEMORY_B (A140) */
#define PETRANV_ENGINE_COMPUTE      (1u << 4)   /* AMPERE_COMPUTE_B  (0xC7C0)       */

/* Pushbuffer submission flags for PetraNvPushAbi */
#define PETRANV_PUSH_NO_PREFETCH    (1u << 0)   /* GP_ENTRY1_NO_PREFETCH            */
#define PETRANV_PUSH_SYNC           (1u << 1)   /* GP_ENTRY1_SYNC                   */

/* Present flags & pixel formats for PetraNvPresentWindow */
#define PETRANV_PRESENT_VSYNC       (1u << 0)   /* Pace to NVDisplay VSync flip     */
#define PETRANV_PRESENT_QUERY       (1u << 1)   /* Query whether WSI present active */
#define PETRANV_PRESENT_PREMUL      (1u << 2)   /* Premultiplied alpha composite    */
#define PETRANV_FMT_BGRA            0u
#define PETRANV_FMT_RGBA            1u

/* Maximum pushbuffer entries per PetraNvSubmitPush call */
#define PETRANV_MAX_PUSHES          64u

/* Coherent 4 KB host-RAM fence page layout (mapped read-only via PetraNvMapFence) */
#define PETRANV_FENCE_VALUE_OFF     0x00u       /* volatile u64: completed seq      */
#define PETRANV_FENCE_TS_OFF        0x08u       /* volatile u64: PTIMER timestamp   */

typedef struct PetraNvInfoAbi {
    petranv_u32 size;                           /* sizeof(PetraNvInfoAbi) == 200    */
    petranv_u32 present;                        /* 1 = real NVIDIA GPU present      */
    petranv_u32 live;                           /* 1 = GSP-RM booted & operational  */
    petranv_u32 chipset;                        /* e.g. 0x172 (GA102)               */
    petranv_u16 vendor_id;                      /* 0x10DE                           */
    petranv_u16 device_id;                      /* e.g. 0x2206 (RTX 3080 10GB)      */
    petranv_u16 pci_rev;
    petranv_u16 pci_bus;
    petranv_u16 pci_dev;
    petranv_u16 pci_func;
    petranv_u32 pcie_gen;
    petranv_u32 pcie_width;
    petranv_u32 has_rebar;
    petranv_u32 rebar_cur_mb;
    petranv_u32 pad0;                           /* explicit 8-byte alignment pad    */
    petranv_u64 vram_size;                      /* total VRAM bytes                 */
    petranv_u64 vram_vis_size;                  /* CPU-visible BAR1 bytes           */
    petranv_u64 bar0_size;                      /* 16 MB PRI MMIO                   */
    petranv_u64 bar3_size;                      /* 32 MB RAMIN aperture             */
    petranv_u32 cls_gpfifo;                     /* 0xC56F (AMPERE_CHANNEL_GPFIFO_A) */
    petranv_u32 cls_eng3d;                      /* 0xC797 (AMPERE_B)                */
    petranv_u32 cls_compute;                    /* 0xC7C0 (AMPERE_COMPUTE_B)        */
    petranv_u32 cls_copy;                       /* 0xC7B5 (AMPERE_DMA_COPY_B)       */
    petranv_u32 cls_m2mf;                       /* 0xA140 (KEPLER_I2M_B)            */
    petranv_u32 cls_eng2d;                      /* 0x902D (FERMI_TWOD_A)            */
    petranv_u32 sm_count;                       /* active SMs (68 on RTX 3080 10GB) */
    petranv_u32 gpc_count;                      /* GPC count (6/7 on GA102)         */
    petranv_u32 tpc_count;                      /* active TPC count                 */
    petranv_u32 l2_cache_size;                  /* L2 cache bytes (5-6 MB GA102)    */
    petranv_u32 max_warps_per_sm;               /* 48 on Ampere GA102               */
    petranv_u32 temp_c;                         /* GPU die temperature in Celsius   */
    petranv_u32 fb_bus_width;                   /* 320-bit (10GB) / 384-bit (12GB)  */
    petranv_u32 reserved;
    char        name[64];
} PetraNvInfoAbi;

typedef struct PetraNvMemInfoAbi {
    petranv_u32 size;                           /* sizeof(PetraNvMemInfoAbi) == 48  */
    petranv_u32 reserved;
    petranv_u64 vram_total;
    petranv_u64 vram_free;
    petranv_u64 vram_vis_total;
    petranv_u64 vram_vis_free;
    petranv_u64 gtt_budget;
} PetraNvMemInfoAbi;

typedef struct PetraNvPushAbi {
    petranv_u64 gpu_va;                         /* 4-byte aligned pushbuffer GPU VA */
    petranv_u32 dw_count;                       /* length in 32-bit dwords          */
    petranv_u32 flags;                          /* PETRANV_PUSH_*                   */
} PetraNvPushAbi;

typedef struct PetraNvFaultAbi {
    petranv_u64 fault_addr;
    petranv_u32 engine_id;
    petranv_u32 fault_type;
    petranv_u32 access_type;
    petranv_u32 valid;
} PetraNvFaultAbi;

typedef struct PetraNvPresentAbi {
    petranv_u32 size;                           /* sizeof(PetraNvPresentAbi) == 48  */
    petranv_u32 width;
    petranv_u32 height;
    petranv_u32 pitch_bytes;
    petranv_u32 format;                         /* PETRANV_FMT_*                    */
    petranv_u32 flags;                          /* PETRANV_PRESENT_*                */
    petranv_u64 hwnd;                           /* target Win32 HWND                */
    petranv_u64 vram_off;                       /* source VRAM offset               */
    petranv_u64 fence_val;                      /* channel fence to await (or 0)    */
} PetraNvPresentAbi;

typedef char petranv_info_abi_assert[(sizeof(PetraNvInfoAbi) == 200) ? 1 : -1];
typedef char petranv_mem_abi_assert[(sizeof(PetraNvMemInfoAbi) == 48) ? 1 : -1];
typedef char petranv_push_abi_assert[(sizeof(PetraNvPushAbi) == 16) ? 1 : -1];
typedef char petranv_fault_abi_assert[(sizeof(PetraNvFaultAbi) == 24) ? 1 : -1];
typedef char petranv_present_abi_assert[(sizeof(PetraNvPresentAbi) == 48) ? 1 : -1];

#endif /* PETRA_NV_ABI_H */

/* petragpu_abi.h -- shared Ring-0 / Ring-3 ABI for petragpu.dll.
 *
 * Included by kernel/gpu/amdgpu.h, apps/petrallm/petrallm.cpp, and tests/programs/ggufbench.cpp so
 * struct layouts cannot drift. Self-contained (no CRT headers required).
 *
 * SECURITY MODEL (dual model):
 *   1. Legacy VMID 0 (PetraGpuCreateContext): direct access to GPU-mapped VRAM
 *      and GART host memory (equivalent to kernel GPU access). Restricted to
 *      trusted executables loaded from the boot ramdisk (X:), unless locally
 *      overridden via the kernel shell command "gpu vmid0 allow". Mutually
 *      exclusive with any other process holding an active GPU context (VMID 0
 *      or VMID 1..7) and with any quarantined VMID whose teardown drain has not
 *      completed. Shader PRIV (bit 20) and DEBUG_MODE (bit 22) bits are
 *      stripped from COMPUTE_PGM_RSRC1 on every dispatch/batch submission.
 *   2. Isolated 4-level GPUVM contexts on VMID 1..7 (PetraGpuCreateVmContext):
 *      up to 7 concurrent per-context page tables restricting GPU access to
 *      owned VRAM and pinned host pages (capped per process at 4 contexts /
 *      4 VMIDs and 512 GPU DMA pins). Multiple processes may hold VMID 1..7
 *      contexts concurrently; mutually exclusive with another process's VMID 0
 *      context or a quarantined VMID 0.
 */
#ifndef PETRA_GPU_ABI_H
#define PETRA_GPU_ABI_H

typedef unsigned short      petragpu_u16;
typedef unsigned int        petragpu_u32;
typedef unsigned long long  petragpu_u64;

typedef struct PetraGpuInfoAbi {
    petragpu_u32 size;                      /* sizeof(PetraGpuInfoAbi) == 120     */
    petragpu_u32 present;                   /* 1 = real AMD GPU, 0 = mock/sim     */
    petragpu_u16 vendor_id, device_id;
    petragpu_u16 is_navi21, has_rebar;
    petragpu_u32 pcie_gen, pcie_width;
    petragpu_u32 rebar_cur_mb, reserved;
    petragpu_u64 vram_size;                 /* bytes                              */
    petragpu_u64 mmio_size;
    petragpu_u64 doorbell_size;
    char         name[64];
} PetraGpuInfoAbi;

typedef struct PetraGpuDispatchAbi {
    petragpu_u64 shader_va;                 /* 256-byte aligned gfx1030 code VA   */
    petragpu_u32 rsrc1;                     /* COMPUTE_PGM_RSRC1                  */
    petragpu_u32 rsrc2;                     /* COMPUTE_PGM_RSRC2                  */
    petragpu_u32 rsrc3;                     /* COMPUTE_PGM_RSRC3                  */
    petragpu_u32 local_x, local_y, local_z; /* workgroup threads (wave32: 32,1,1) */
    petragpu_u32 grid_x, grid_y, grid_z;    /* workgroups                         */
    petragpu_u32 num_user_sgprs;            /* 0..16                              */
    petragpu_u32 user_sgprs[16];            /* COMPUTE_USER_DATA_0..15            */
} PetraGpuDispatchAbi;

/* PetraGpuSubmitDispatch(ctx, desc, fence_out) and
 * PetraGpuSubmitBatch(ctx, descs, count <= 2048, fence_out):
 *   - The kernel reads each descriptor once into kernel memory and validates the
 *     copy. If any descriptor of a batch is invalid, the call returns 0 and emits
 *     nothing.
 *   - fence_out may be NULL. Either way, when the call returns, the doorbell has
 *     been written for every packet the call emitted.
 *   - A return of 0 after validation (ring full for 5 s, process killed) can leave
 *     a prefix of the batch emitted and committed. That prefix runs on the GPU
 *     before any work submitted later.
 * PetraGpuWriteVram(ctx, dst_gva, src_uva, bytes <= 65536, fence_out):
 *   - Copies 4-byte-aligned small data from ring-3 memory into dst_gva inline on the
 *     MEC0 compute ring (PACKET3_WRITE_DATA, DST_SEL=TC_L2, WR_CONFIRM=1), avoiding
 *     an SDMA round trip and GL2 invalidate. Ordered before subsequent MEC dispatches.
 * PetraGpuCreateIB(ctx, descs, count <= 2048, out_ib) /
 * PetraGpuSubmitIB(ctx, ib, fence_out) / PetraGpuDestroyIB(ctx, ib):
 *   - Compiles validated dispatch descriptors once into a kernel-owned host-RAM
 *     indirect buffer mapped read-only in GART, and executes it via a 4-dword
 *     PACKET3_INDIRECT_BUFFER on MEC0.
 * PetraGpuWaitFence returns 0 at once for a fence value that was never issued.
 * A blocking PetraGpuWaitFenceEx wait of >= 30 s that times out marks that ring
 * (SDMA0, MEC0, or GFX0) failed; shorter waits (PetraGpuWaitFence 10 s,
 * PetraGpuWaitFenceEx < 30 s, and 5 s context teardown drains) time out without
 * poisoning the shared ring. Once a ring is marked failed, submits to it return
 * 0 and waits return 0 unless the fence already passed. */

#define PETRAGPU_WRITE_VRAM_MAX   65536u
#define PETRAGPU_DISPATCH_BARRIER 0x80000000u

typedef char petragpu_info_abi_size_assert[(sizeof(PetraGpuInfoAbi) == 120) ? 1 : -1];
typedef char petragpu_dispatch_abi_size_assert[(sizeof(PetraGpuDispatchAbi) == 112) ? 1 : -1];

/* Coherent 4 KB Host-RAM fence page layout (mapped read-only via PetraGpuMapFence).
 * Offsets are on separate 64-byte cache lines to avoid false sharing between rings. */
#define PETRAGPU_FENCE_SDMA_OFF  0x00u          /* volatile u32: last completed SDMA0 seq */
#define PETRAGPU_FENCE_MEC_OFF   0x40u          /* volatile u64: last completed MEC0 seq  */
#define PETRAGPU_FENCE_GFX_OFF   0x80u          /* volatile u64: last completed GFX0 seq  */
#define PETRAGPU_FENCE_MEC_FLAG  (1ull << 63)   /* bit 63 distinguishes MEC0 fence        */
#define PETRAGPU_FENCE_GFX_FLAG  (1ull << 62)   /* bit 62 distinguishes GFX0 fence        */

/* Ring selector for PetraGpuSubmitCs */
#define PETRAGPU_RING_GFX        0u
#define PETRAGPU_RING_MEC        1u

/* Flags for PetraGpuAllocVramEx */
#define PETRAGPU_ALLOC_VRAM_VIS  (1u << 0)      /* CPU-visible BAR0 VRAM window           */

/* Flags for PetraGpuVmMapVram / PetraGpuVmMapUser */
#define PETRAGPU_VM_WRITE        (1u << 0)
#define PETRAGPU_VM_EXE          (1u << 1)
#define PETRAGPU_VM_UC           (1u << 2)      /* MTYPE_UC instead of MTYPE_NC           */

/* Flags for PetraGpuCsIbAbi */
#define PETRAGPU_IB_CE           (1u << 0)      /* GFX0 constant engine IB                */

typedef struct PetraGpuCsIbAbi {
    petragpu_u64 ib_va;                         /* 4-byte aligned GPU VA in context VM    */
    petragpu_u32 dw_count;                      /* length in dwords                       */
    petragpu_u32 flags;                         /* PETRAGPU_IB_*                          */
} PetraGpuCsIbAbi;

typedef struct PetraGpuHwInfoAbi {
    petragpu_u32 size;                          /* sizeof(PetraGpuHwInfoAbi) == 128       */
    petragpu_u32 live;                          /* 1 = real supported AMD GPU hardware    */
    petragpu_u16 vendor_id, device_id;
    petragpu_u16 pci_rev, pci_bus;
    petragpu_u16 pci_dev, pci_func;
    petragpu_u32 gb_addr_config;                /* live GC GB_ADDR_CONFIG                 */
    petragpu_u32 rb_backend_disable;            /* live CC_RB_BACKEND_DISABLE             */
    petragpu_u32 user_rb_backend_disable;       /* live GC_USER_RB_BACKEND_DISABLE        */
    petragpu_u32 num_se;                        /* 4 on Navi 21, 1 on Phoenix 780M        */
    petragpu_u32 num_sa_per_se;                 /* 2 on Navi 21 and Phoenix 780M          */
    petragpu_u32 max_cu_per_sh;                 /* 10 on Navi 21, 6 on Phoenix 780M       */
    petragpu_u32 cu_bitmap[4][2];               /* active CU mask per [se][sa]            */
    petragpu_u32 gc_ip_ver;                     /* (major<<16)|(minor<<8)|rev (0=legacy)  */
    petragpu_u64 vram_size;                     /* total GPU VRAM bytes                   */
    petragpu_u64 vram_vis_size;                 /* CPU-visible BAR0 allocatable bytes     */
    petragpu_u64 gart_size;                     /* total host-RAM GTT budget bytes        */
    petragpu_u64 vram_base_va;                  /* VMID0 FB base (info only)              */
    petragpu_u32 max_engine_clk_khz;
    petragpu_u32 max_memory_clk_khz;
    petragpu_u32 l2_cache_size;                 /* bytes (4 MB Navi 21, 2 MB Phoenix)     */
    petragpu_u32 l3_cache_size_mb;              /* MB (128 MB Navi 21, 0 MB Phoenix)      */
} PetraGpuHwInfoAbi;

#define PETRAGPU_IP_VER(maj, min, rev) ((((petragpu_u32)(maj) & 0xFFu) << 16) | \
                                        (((petragpu_u32)(min) & 0xFFu) << 8)  | \
                                        ((petragpu_u32)(rev) & 0xFFu))
#define PETRAGPU_IP_MAJOR(v)           (((petragpu_u32)(v) >> 16) & 0xFFu)
#define PETRAGPU_IP_MINOR(v)           (((petragpu_u32)(v) >> 8)  & 0xFFu)
#define PETRAGPU_IP_REV(v)             ((petragpu_u32)(v) & 0xFFu)

typedef struct PetraGpuVmFaultAbi {
    petragpu_u64 fault_addr;
    petragpu_u32 status;
    petragpu_u32 vmid;
} PetraGpuVmFaultAbi;

/* Flags and formats for PetraGpuPresentWindow(ctx, const PetraGpuPresentAbi *desc). */
#define PETRAGPU_PRESENT_VSYNC        (1u << 0) /* pace to next DCN3 VSync flip (FIFO)    */
#define PETRAGPU_PRESENT_QUERY        (1u << 1) /* query only: 1 if zero-copy WSI active  */
#define PETRAGPU_PRESENT_PREMUL_ALPHA (1u << 2) /* premultiplied BGRA per-pixel alpha     */
#define PETRAGPU_FMT_BGRA        0u             /* B8G8R8X8 / B8G8R8A8 linear             */
#define PETRAGPU_FMT_RGBA        1u             /* R8G8R8X8 / R8G8R8A8 linear (swap R/B)  */

typedef struct PetraGpuPresentAbi {
    petragpu_u32 size;                          /* sizeof(PetraGpuPresentAbi) == 48       */
    petragpu_u32 width;                         /* surface width in pixels                */
    petragpu_u32 height;                        /* surface height in pixels               */
    petragpu_u32 pitch_bytes;                   /* row stride in bytes (>= width * 4)     */
    petragpu_u32 format;                        /* PETRAGPU_FMT_*                         */
    petragpu_u32 flags;                         /* PETRAGPU_PRESENT_*                     */
    petragpu_u64 hwnd;                          /* target Win32 HWND                      */
    petragpu_u64 vram_off;                      /* linear VRAM offset owned by ctx        */
    petragpu_u64 gfx_fence;                     /* GFX0 completion fence (0 = none)       */
} PetraGpuPresentAbi;

#define PETRAGPU_MEMSTAT_MAX_PROCS 16

typedef struct PetraGpuMemStatAbi {
    petragpu_u32 size;                          /* sizeof(PetraGpuMemStatAbi) == 312      */
    petragpu_u32 live;                          /* 1 if live Navi 21 hardware present     */
    petragpu_u64 vram_total;                    /* total physical VRAM bytes              */
    petragpu_u64 vram_used;                     /* total VRAM bytes in use                */
    petragpu_u64 vram_free;                     /* free allocatable VRAM bytes            */
    petragpu_u64 vram_app;                      /* VRAM bytes held by ring-3 contexts     */
    petragpu_u64 vram_max_alloc;                /* largest 2MB-aligned single alloc now   */
    petragpu_u32 nprocs;                        /* entries populated in proc_pid/vram     */
    petragpu_u32 reserved;
    petragpu_u32 proc_pid[PETRAGPU_MEMSTAT_MAX_PROCS];
    petragpu_u64 proc_vram[PETRAGPU_MEMSTAT_MAX_PROCS];
    char         name[64];
} PetraGpuMemStatAbi;

typedef char petragpu_cs_ib_abi_size_assert[(sizeof(PetraGpuCsIbAbi) == 16) ? 1 : -1];
typedef char petragpu_hw_info_abi_size_assert[(sizeof(PetraGpuHwInfoAbi) == 128) ? 1 : -1];
typedef char petragpu_vm_fault_abi_size_assert[(sizeof(PetraGpuVmFaultAbi) == 16) ? 1 : -1];
typedef char petragpu_present_abi_size_assert[(sizeof(PetraGpuPresentAbi) == 48) ? 1 : -1];
typedef char petragpu_mem_stat_abi_size_assert[(sizeof(PetraGpuMemStatAbi) == 312) ? 1 : -1];

#endif /* PETRA_GPU_ABI_H */

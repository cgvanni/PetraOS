/*
 * Copyright © 2026 PetraOS
 * SPDX-License-Identifier: MIT
 */

#ifndef RADV_PETRA_WINSYS_H
#define RADV_PETRA_WINSYS_H

#include <stdbool.h>
#include <stdint.h>
#include "ac_gpu_info.h"
#include "radv_radeon_winsys.h"
#include "util/simple_mtx.h"
#include "util/vma.h"
#include "vk_sync.h"

/* Single source of truth synced from kernel/gpu/petragpu_abi.h by tools/build_mesa.py. */
#include "petragpu_abi.h"

/* AMD PCI device IDs (mirrors kernel/gpu/amdgpu.h) */
#ifndef PCI_DEV_NAVI21_XTX
#define PCI_DEV_NAVI21_XTX  0x73BFu
#endif
#ifndef PCI_DEV_PHOENIX_1
#define PCI_DEV_PHOENIX_1   0x15BFu
#endif
#ifndef PCI_DEV_PHOENIX_2
#define PCI_DEV_PHOENIX_2   0x15C8u
#endif
#ifndef PCI_DEV_HAWK_POINT
#define PCI_DEV_HAWK_POINT  0x1900u
#endif

/* GC 10.3.0 register bitfield shifts (amdgpu gc_10_3_0_sh_mask.h) */
#ifndef CC_RB_BACKEND_DISABLE__BACKEND_DISABLE__SHIFT
#define CC_RB_BACKEND_DISABLE__BACKEND_DISABLE__SHIFT 16
#endif
#ifndef GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE__SHIFT
#define GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE__SHIFT   3
#endif

struct petra_gpu_api {
   bool loaded;
   uint64_t (*GetHwInfo)(PetraGpuHwInfoAbi *out, uint64_t size);
   uint64_t (*CreateVmContext)(uint64_t flags);
   uint64_t (*DestroyContext)(uint64_t ctx);
   uint64_t (*AllocVramEx)(uint64_t ctx, uint64_t size, uint64_t align, uint64_t flags, uint64_t *out_off);
   uint64_t (*FreeVram)(uint64_t ctx, uint64_t vram_off);
   uint64_t (*MapVram)(uint64_t ctx, uint64_t vram_off, uint64_t size, uint64_t *out_uva);
   uint64_t (*UnmapVram)(uint64_t ctx, uint64_t uva);
   uint64_t (*VmMapVram)(uint64_t ctx, uint64_t gpu_va, uint64_t vram_off, uint64_t size, uint64_t flags);
   uint64_t (*VmMapUser)(uint64_t ctx, uint64_t gpu_va, uint64_t user_va, uint64_t size, uint64_t flags);
   uint64_t (*VmUnmap)(uint64_t ctx, uint64_t gpu_va, uint64_t size);
   uint64_t (*SubmitCs)(uint64_t ctx, uint64_t ring_id, const PetraGpuCsIbAbi *ibs, uint64_t count,
                        uint64_t *fence_out);
   uint64_t (*WaitFenceEx)(uint64_t ctx, uint64_t fence, uint64_t timeout_ms);
   uint64_t (*MapFence)(uint64_t ctx, uint64_t *out_uva);
   uint64_t (*QueryFault)(uint64_t ctx, PetraGpuVmFaultAbi *out, uint64_t clear);
   uint64_t (*PresentWindow)(uint64_t ctx, const PetraGpuPresentAbi *desc);
};

/* VMID1 GPU virtual address layout:
 *   32-bit window (address32_hi = 1): [0x0000_0001_0000_0000 .. 0x0000_0001_FFFF_0000)
 *   48-bit window:                    [0x0000_0002_0000_0000 .. 0x0000_00FF_0000_0000)
 */
#define PETRA_VA32_BASE    0x0000000100000000ull
#define PETRA_VA32_SIZE    0x00000000FFFF0000ull
#define PETRA_VA64_BASE    0x0000000200000000ull
#define PETRA_VA64_SIZE    0x000000FD00000000ull

#define PETRA_MAX_IBS_PER_SUBMIT 16u

struct radv_petra_winsys {
   struct radeon_winsys base;
   struct radeon_info info;
   const struct petra_gpu_api *api;

   uint64_t ctx_handle;
   volatile uint8_t *fence_page;
   bool live;
   bool chain_ib;
   bool dump_ibs;

   simple_mtx_t va_mtx;
   struct util_vma_heap va_heap_32;
   struct util_vma_heap va_heap_64;

   simple_mtx_t submit_mtx;
   uint64_t last_fence[2]; /* 0 = GFX, 1 = MEC */

   simple_mtx_t deferred_mtx;
   struct list_head deferred_bos;

   uint64_t allocated_vram;
   uint64_t allocated_vram_vis;
   uint64_t allocated_gtt;
   uint64_t next_obj_id;
   int32_t vram_mapped_count;
};

struct radv_petra_winsys_bo {
   struct radeon_winsys_bo base;
   uint64_t alloc_size;
   uint64_t vram_off;
   void *host_ptr;
   bool is_vram;
   bool is_vram_vis;
   bool is_host_owned;
   bool is_va_32bit;
   bool is_vm_mapped;

   simple_mtx_t map_mtx;
   int map_count;

   struct list_head deferred_link;
   uint64_t retire_fence[2];

   struct radeon_bo_metadata md;
};

struct radv_petra_ctx {
   struct radv_petra_winsys *ws;
   uint64_t last_fence[2];
};

struct radv_petra_sync {
   struct vk_sync base;
   simple_mtx_t mtx;
   bool signaled;
   bool pending;
   uint64_t fence;
   struct radv_petra_winsys *ws;
};

static inline struct radv_petra_winsys *
radv_petra_winsys(struct radeon_winsys *base)
{
   return (struct radv_petra_winsys *)base;
}

static inline struct radv_petra_winsys_bo *
radv_petra_winsys_bo(struct radeon_winsys_bo *bo)
{
   return (struct radv_petra_winsys_bo *)bo;
}

static inline struct radv_petra_ctx *
radv_petra_ctx(struct radeon_winsys_ctx *ctx)
{
   return (struct radv_petra_ctx *)ctx;
}

const struct petra_gpu_api *radv_petra_load_api(void);
void radv_petra_init_sync_type(struct vk_sync_type *sync_type);
bool radv_petra_fence_is_complete(struct radv_petra_winsys *ws, uint64_t fence);
VkResult radv_petra_fence_wait(struct radv_petra_winsys *ws, uint64_t fence, uint64_t abs_timeout_ns);
void radv_petra_sync_attach_fence(struct vk_sync *vk_sync, struct radv_petra_winsys *ws, uint64_t fence);
VkResult radv_petra_sync_wait_for_submit(struct vk_sync *vk_sync, uint32_t target_ring);

void radv_petra_bo_gc(struct radv_petra_winsys *ws, bool wait_all);
void radv_petra_bo_init_functions(struct radv_petra_winsys *ws);
void radv_petra_cs_init_functions(struct radv_petra_winsys *ws);
bool radv_petra_wsi_present_fenced(struct radeon_winsys *rws, struct radeon_winsys_bo *bo, void *hwnd,
                                   uint32_t width, uint32_t height, uint32_t row_pitch,
                                   uint32_t format, bool vsync, bool premul_alpha,
                                   struct vk_sync *sync);

#endif /* RADV_PETRA_WINSYS_H */

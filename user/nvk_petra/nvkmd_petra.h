/* nvkmd_petra.h -- PetraOS nvkmd backend for Mesa 26.3.1 NVK (NVIDIA Ampere GA102).
 *
 * Implements Mesa's 5-object nvkmd interface (pdev, dev, mem, va, ctx) directly
 * over PetraOS's built-in Ring-3 petranv.dll syscalls, with zero DRM/libdrm
 * dependency. Synced into third_party/mesa/src/nouveau/vulkan/nvkmd/petra/
 * alongside petranv_abi.h by tools/build_mesa.py.
 */
#ifndef NVKMD_PETRA_H
#define NVKMD_PETRA_H 1

#include "../nvkmd.h"
#include "util/simple_mtx.h"
#include "util/u_dynarray.h"
#include "util/u_memory.h"
#include "util/vma.h"
#include "vk_sync.h"

#include "petranv_abi.h"

/* 40-bit Ampere GA102 GPFIFO VA ranges (strictly below kernel-private window 0xFF00000000) */
#define NVKMD_PETRA_HEAP_START          (1ull << 32)
#define NVKMD_PETRA_HEAP_END            (1ull << 39)
#define NVKMD_PETRA_REPLAY_HEAP_START   (1ull << 39)
#define NVKMD_PETRA_REPLAY_HEAP_END     0x000000FF00000000ull

struct petra_nv_api {
   bool loaded;
   uint64_t (__cdecl *GetInfo)(PetraNvInfoAbi *out);
   uint64_t (__cdecl *QueryMem)(PetraNvMemInfoAbi *out);
   uint64_t (__cdecl *CreateContext)(uint64_t flags, uint64_t *out_h);
   uint64_t (__cdecl *DestroyContext)(uint64_t h);
   uint64_t (__cdecl *AllocVram)(uint64_t h, uint64_t size, uint64_t align, uint64_t flags, uint64_t *out_off);
   uint64_t (__cdecl *FreeVram)(uint64_t h, uint64_t vram_off);
   uint64_t (__cdecl *MapVram)(uint64_t h, uint64_t vram_off, uint64_t size, uint64_t *out_uva);
   uint64_t (__cdecl *UnmapVram)(uint64_t h, uint64_t uva);
   uint64_t (__cdecl *VmMapVram)(uint64_t h, uint64_t gpu_va, uint64_t vram_off, uint64_t size,
                                 uint64_t pte_kind, uint64_t flags);
   uint64_t (__cdecl *VmMapUser)(uint64_t h, uint64_t gpu_va, uint64_t user_va, uint64_t size, uint64_t flags);
   uint64_t (__cdecl *VmUnmap)(uint64_t h, uint64_t gpu_va, uint64_t size);
   uint64_t (__cdecl *CreateChannel)(uint64_t h, uint64_t engine_mask, uint64_t *out_ch);
   uint64_t (__cdecl *DestroyChannel)(uint64_t h, uint64_t ch);
   uint64_t (__cdecl *SubmitPush)(uint64_t h, uint64_t ch, const PetraNvPushAbi *pushes,
                                  uint64_t count, uint64_t *fence_out);
   uint64_t (__cdecl *WaitFence)(uint64_t h, uint64_t ch, uint64_t fence, uint64_t timeout_ms);
   uint64_t (__cdecl *MapFence)(uint64_t h, uint64_t ch, uint64_t *out_va);
   uint64_t (__cdecl *QueryFault)(uint64_t h, PetraNvFaultAbi *out, uint64_t clear);
   uint64_t (__cdecl *PresentWindow)(uint64_t h, const PetraNvPresentAbi *desc);
};

#define NVKMD_PETRA_SYNC_MAX_PENDING 64

struct nvkmd_petra_sync_point {
   bool active;
   uint64_t value;
   uint64_t ctx_h;
   uint64_t chan_h;
   uint64_t fence;
   volatile const uint8_t *fence_page;
};

struct nvkmd_petra_sync {
   struct vk_sync base;
   simple_mtx_t mtx;
   bool is_timeline;
   uint64_t value;
   struct nvkmd_petra_sync_point pending[NVKMD_PETRA_SYNC_MAX_PENDING];
   const struct petra_nv_api *api;
};

bool nvkmd_petra_is_petra_sync(const struct vk_sync *sync);
uint64_t nvkmd_petra_read_fence_u64(volatile const uint8_t *fence_page);
void nvkmd_petra_sync_poll_locked(struct nvkmd_petra_sync *ps);
VkResult nvkmd_petra_wait_fence_fast(const struct petra_nv_api *api,
                                     uint64_t ctx_h, uint64_t chan_h,
                                     volatile const uint8_t *fence_page,
                                     uint64_t fence, uint64_t abs_timeout_ns);

struct nvkmd_petra_pdev {
   struct nvkmd_pdev base;
   const struct petra_nv_api *api;
   PetraNvInfoAbi hw;
   struct vk_sync_type sync_type;
   struct vk_sync_type timeline_sync_type;
   const struct vk_sync_type *sync_types[3];
};
NVKMD_DECL_SUBCLASS(pdev, petra);

struct nvkmd_petra_dev {
   struct nvkmd_dev base;
   const struct petra_nv_api *api;
   uint64_t ctx_h;
   simple_mtx_t heap_mtx;
   struct util_vma_heap heap;
   struct util_vma_heap replay_heap;
   uint32_t next_log_handle;
};
NVKMD_DECL_SUBCLASS(dev, petra);

struct nvkmd_petra_mem {
   struct nvkmd_mem base;
   bool is_vram;
   bool is_vram_vis;
   uint64_t vram_off;
   void *host_ptr;
   uint8_t pte_kind;
   uint32_t log_handle;
};
NVKMD_DECL_SUBCLASS(mem, petra);

struct nvkmd_petra_va {
   struct nvkmd_va base;
   bool mapped_sparse;
   bool ever_mapped;
};
NVKMD_DECL_SUBCLASS(va, petra);

struct nvkmd_petra_ctx {
   struct nvkmd_ctx base;
   bool is_bind;
   uint64_t chan_h;
   volatile uint8_t *fence_page;
   uint64_t last_fence;
   struct util_dynarray pending_pushes;
   simple_mtx_t submit_mtx;
};
NVKMD_DECL_SUBCLASS(ctx, petra);

/* API loader & entry points */
const struct petra_nv_api *nvkmd_petra_load_api(void);
void nvkmd_petra_init_sync_types(struct vk_sync_type *binary_type,
                                 struct vk_sync_type *timeline_type);

VkResult MUST_CHECK
nvkmd_petra_try_create_pdev(struct vk_object_base *log_obj,
                            enum nvk_debug debug_flags,
                            struct nvkmd_pdev **pdev_out);

VkResult MUST_CHECK
nvkmd_petra_create_dev(struct nvkmd_pdev *pdev,
                       struct vk_object_base *log_obj,
                       struct nvkmd_dev **dev_out);

VkResult MUST_CHECK
nvkmd_petra_alloc_mem(struct nvkmd_dev *dev,
                      struct vk_object_base *log_obj,
                      uint64_t size_B, uint64_t align_B,
                      enum nvkmd_mem_flags flags,
                      struct nvkmd_mem **mem_out);

VkResult MUST_CHECK
nvkmd_petra_alloc_tiled_mem(struct nvkmd_dev *dev,
                            struct vk_object_base *log_obj,
                            uint64_t size_B, uint64_t align_B,
                            uint8_t pte_kind, uint16_t tile_mode,
                            enum nvkmd_mem_flags flags,
                            struct nvkmd_mem **mem_out);

VkResult MUST_CHECK
nvkmd_petra_alloc_va(struct nvkmd_dev *dev,
                     struct vk_object_base *log_obj,
                     enum nvkmd_va_flags flags, uint8_t pte_kind,
                     uint64_t size_B, uint64_t align_B,
                     uint64_t fixed_addr, struct nvkmd_va **va_out);

VkResult MUST_CHECK
nvkmd_petra_create_ctx(struct nvkmd_dev *dev,
                       struct vk_object_base *log_obj,
                       enum nvkmd_engines engines,
                       struct nvkmd_ctx **ctx_out);

bool nvkmd_petra_wsi_can_present(struct nvkmd_dev *dev, void *hwnd);
bool nvkmd_petra_wsi_mem_is_presentable(struct nvkmd_dev *dev, struct nvkmd_mem *mem);
bool nvkmd_petra_wsi_present(struct nvkmd_dev *dev, struct nvkmd_mem *mem,
                             void *hwnd, uint32_t width, uint32_t height,
                             uint32_t row_pitch, uint32_t format, bool vsync,
                             bool premul_alpha);

#endif /* NVKMD_PETRA_H */

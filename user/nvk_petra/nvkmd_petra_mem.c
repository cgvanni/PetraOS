/* nvkmd_petra_mem.c -- PetraOS VRAM & host-pinned BO allocation and CPU mapping for NVK. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "nvkmd_petra.h"
#include "util/u_math.h"
#include "vk_log.h"

#include <stdio.h>

static void
nvkmd_petra_mem_free(struct nvkmd_mem *_mem)
{
   struct nvkmd_petra_mem *mem = nvkmd_petra_mem(_mem);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_mem->dev);

   if (mem->base.va) {
      nvkmd_va_free(mem->base.va);
      mem->base.va = NULL;
   }
   if (mem->is_vram) {
      dev->api->FreeVram(dev->ctx_h, mem->vram_off);
   } else if (mem->host_ptr) {
      VirtualFree(mem->host_ptr, 0, MEM_RELEASE);
      mem->host_ptr = NULL;
   }
   FREE(mem);
}

static VkResult
nvkmd_petra_mem_map(struct nvkmd_mem *_mem,
                    struct vk_object_base *log_obj,
                    enum nvkmd_mem_map_flags flags,
                    void *fixed_addr,
                    void **map_out)
{
   (void)flags; (void)fixed_addr;
   struct nvkmd_petra_mem *mem = nvkmd_petra_mem(_mem);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_mem->dev);

   if (!mem->is_vram) {
      if (!mem->host_ptr)
         return vk_error(log_obj, VK_ERROR_MEMORY_MAP_FAILED);
      *map_out = mem->host_ptr;
      return VK_SUCCESS;
   }

   if (!mem->is_vram_vis)
      return vk_error(log_obj, VK_ERROR_MEMORY_MAP_FAILED);

   uint64_t uva = 0;
   if (!dev->api->MapVram(dev->ctx_h, mem->vram_off, mem->base.size_B, &uva) || !uva) {
      fprintf(stderr, "nvkmd_petra: MapVram FAILED (off=0x%llx sz=%llu)\n",
              (unsigned long long)mem->vram_off, (unsigned long long)mem->base.size_B);
      return vk_error(log_obj, VK_ERROR_MEMORY_MAP_FAILED);
   }
   if (uva > (uint64_t)UINTPTR_MAX) {
      dev->api->UnmapVram(dev->ctx_h, uva);
      return vk_error(log_obj, VK_ERROR_MEMORY_MAP_FAILED);
   }

   *map_out = (void *)(uintptr_t)uva;
   return VK_SUCCESS;
}

static void
nvkmd_petra_mem_unmap(struct nvkmd_mem *_mem,
                      enum nvkmd_mem_map_flags flags,
                      void *map)
{
   (void)flags;
   struct nvkmd_petra_mem *mem = nvkmd_petra_mem(_mem);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_mem->dev);

   if (mem->is_vram && map)
      dev->api->UnmapVram(dev->ctx_h, (uint64_t)(uintptr_t)map);
}

static void
nvkmd_petra_mem_sync_noop(struct nvkmd_mem *mem, uint64_t offset_B, uint64_t range_B)
{
   (void)mem; (void)offset_B; (void)range_B;
   MemoryBarrier();
}

static uint32_t
nvkmd_petra_mem_log_handle(struct nvkmd_mem *_mem)
{
   struct nvkmd_petra_mem *mem = nvkmd_petra_mem(_mem);
   return mem->log_handle;
}

const struct nvkmd_mem_ops nvkmd_petra_mem_ops = {
   .free           = nvkmd_petra_mem_free,
   .map            = nvkmd_petra_mem_map,
   .unmap          = nvkmd_petra_mem_unmap,
   .overmap        = NULL,
   .sync_to_gpu    = nvkmd_petra_mem_sync_noop,
   .sync_from_gpu  = nvkmd_petra_mem_sync_noop,
   .export_dma_buf = NULL,
   .log_handle     = nvkmd_petra_mem_log_handle,
};

static VkResult
alloc_mem_internal(struct nvkmd_dev *_dev,
                   struct vk_object_base *log_obj,
                   uint64_t size_B, uint64_t align_B,
                   uint8_t pte_kind,
                   enum nvkmd_mem_flags flags,
                   struct nvkmd_mem **mem_out)
{
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_dev);
   uint32_t bind_align = _dev->pdev->bind_align_B;
   uint64_t eff_align = MAX2(align_B, (uint64_t)bind_align);
   uint64_t eff_size  = align64(size_B, eff_align);

   struct nvkmd_petra_mem *mem = CALLOC_STRUCT(nvkmd_petra_mem);
   if (!mem)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   bool want_gart = (flags & NVKMD_MEM_GART) != 0;
   bool want_vram = (flags & (NVKMD_MEM_VRAM | NVKMD_MEM_LOCAL)) != 0 && !want_gart;
   bool want_map  = (flags & NVKMD_MEM_CAN_MAP) != 0;

   if (want_vram) {
      uint64_t vflags = PETRANV_ALLOC_ZERO | (want_map ? PETRANV_ALLOC_VRAM_VIS : 0ull);
      if (dev->api->AllocVram(dev->ctx_h, eff_size, eff_align, vflags, &mem->vram_off)) {
         mem->is_vram     = true;
         mem->is_vram_vis = want_map;
      } else if (flags & NVKMD_MEM_VRAM) {
         fprintf(stderr, "nvkmd_petra: AllocVram FAILED (sz=%llu align=%llu vis=%d)\n",
                 (unsigned long long)eff_size, (unsigned long long)eff_align, want_map ? 1 : 0);
         FREE(mem);
         return vk_error(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      }
   }

   if (!mem->is_vram) {
      if (eff_size > (uint64_t)SIZE_MAX) {
         FREE(mem);
         return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      mem->host_ptr = VirtualAlloc(NULL, (SIZE_T)eff_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      if (!mem->host_ptr) {
         fprintf(stderr, "nvkmd_petra: VirtualAlloc FAILED (sz=%llu)\n",
                 (unsigned long long)eff_size);
         FREE(mem);
         return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
   }

   mem->pte_kind   = pte_kind;
   mem->log_handle = p_atomic_inc_return(&dev->next_log_handle);

   nvkmd_mem_init(_dev, &mem->base, &nvkmd_petra_mem_ops, flags, eff_size, bind_align);

   /* Automatically allocate and bind a fixed VA for standard NVK internal BOs. */
   enum nvkmd_va_flags va_flags = mem->is_vram ? 0 : NVKMD_VA_GART;
   VkResult res = nvkmd_petra_alloc_va(_dev, log_obj, va_flags, pte_kind,
                                       eff_size, eff_align, 0, &mem->base.va);
   if (res != VK_SUCCESS) {
      nvkmd_mem_unref(&mem->base);
      return res;
   }
   res = nvkmd_va_bind_mem(mem->base.va, log_obj, 0, &mem->base, 0, eff_size);
   if (res != VK_SUCCESS) {
      nvkmd_mem_unref(&mem->base);
      return res;
   }

   *mem_out = &mem->base;
   return VK_SUCCESS;
}

VkResult
nvkmd_petra_alloc_mem(struct nvkmd_dev *dev,
                      struct vk_object_base *log_obj,
                      uint64_t size_B, uint64_t align_B,
                      enum nvkmd_mem_flags flags,
                      struct nvkmd_mem **mem_out)
{
   return alloc_mem_internal(dev, log_obj, size_B, align_B, 0, flags, mem_out);
}

VkResult
nvkmd_petra_alloc_tiled_mem(struct nvkmd_dev *dev,
                            struct vk_object_base *log_obj,
                            uint64_t size_B, uint64_t align_B,
                            uint8_t pte_kind, uint16_t tile_mode,
                            enum nvkmd_mem_flags flags,
                            struct nvkmd_mem **mem_out)
{
   (void)tile_mode;
   return alloc_mem_internal(dev, log_obj, size_B, align_B, pte_kind, flags, mem_out);
}

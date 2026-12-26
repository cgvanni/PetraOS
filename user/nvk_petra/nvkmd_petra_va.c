/* nvkmd_petra_va.c -- PetraOS 5-level GA102 GMMU virtual address allocator and VM_BIND. */
#include "nvkmd_petra.h"
#include "util/u_math.h"
#include "vk_log.h"

#include <inttypes.h>
#include <stdio.h>

static VkResult
alloc_heap_addr(struct nvkmd_petra_dev *dev,
                struct vk_object_base *log_obj,
                enum nvkmd_va_flags flags,
                uint64_t size_B, uint64_t align_B,
                uint64_t fixed_addr, uint64_t *addr_out)
{
   simple_mtx_lock(&dev->heap_mtx);
   VkResult res = VK_SUCCESS;
   if (flags & NVKMD_VA_ALLOC_FIXED) {
      if (fixed_addr < NVKMD_PETRA_REPLAY_HEAP_START ||
          fixed_addr >= NVKMD_PETRA_REPLAY_HEAP_END ||
          (fixed_addr & (align_B - 1ull)) ||
          !util_vma_heap_alloc_addr(&dev->replay_heap, fixed_addr, size_B)) {
         res = vk_error(log_obj, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS);
      } else {
         *addr_out = fixed_addr;
      }
   } else if (flags & NVKMD_VA_REPLAY) {
      *addr_out = util_vma_heap_alloc(&dev->replay_heap, size_B, align_B);
      if (*addr_out == 0)
         res = vk_error(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   } else {
      *addr_out = util_vma_heap_alloc(&dev->heap, size_B, align_B);
      if (*addr_out == 0)
         res = vk_error(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   simple_mtx_unlock(&dev->heap_mtx);
   return res;
}

static void
free_heap_addr(struct nvkmd_petra_dev *dev, enum nvkmd_va_flags flags,
               uint64_t addr, uint64_t size_B)
{
   simple_mtx_lock(&dev->heap_mtx);
   if (flags & (NVKMD_VA_REPLAY | NVKMD_VA_ALLOC_FIXED))
      util_vma_heap_free(&dev->replay_heap, addr, size_B);
   else
      util_vma_heap_free(&dev->heap, addr, size_B);
   simple_mtx_unlock(&dev->heap_mtx);
}

static void
nvkmd_petra_va_free(struct nvkmd_va *_va)
{
   struct nvkmd_petra_va *va = nvkmd_petra_va(_va);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_va->dev);

   bool unmap_ok = true;
   if (va->ever_mapped) {
      unmap_ok = dev->api->VmUnmap(dev->ctx_h, va->base.addr, va->base.size_B) != 0;
      if (!unmap_ok) {
         fprintf(stderr, "nvkmd_petra: VmUnmap failed on va_free (va=0x%llx sz=%llu); leaking VA range\n",
                 (unsigned long long)va->base.addr, (unsigned long long)va->base.size_B);
      }
   }
   if (unmap_ok)
      free_heap_addr(dev, va->base.flags, va->base.addr, va->base.size_B);
   FREE(va);
}

static VkResult
nvkmd_petra_va_bind_mem(struct nvkmd_va *_va,
                        struct vk_object_base *log_obj,
                        uint64_t va_offset_B,
                        struct nvkmd_mem *_mem,
                        uint64_t mem_offset_B,
                        uint64_t range_B)
{
   struct nvkmd_petra_va *va = nvkmd_petra_va(_va);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_va->dev);
   struct nvkmd_petra_mem *mem = nvkmd_petra_mem(_mem);

   if (va_offset_B > va->base.size_B || range_B > va->base.size_B - va_offset_B ||
       mem_offset_B > mem->base.size_B || range_B > mem->base.size_B - mem_offset_B)
      return vk_error(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   if (!mem->is_vram && mem_offset_B > (uint64_t)SIZE_MAX)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   uint64_t gpu_va = va->base.addr + va_offset_B;
   uint64_t flags = PETRANV_VM_WRITE;

   /* Only unmap first when this VA has prior sparse or bound mappings. */
   if (va->ever_mapped)
      dev->api->VmUnmap(dev->ctx_h, gpu_va, range_B);

   bool ok;
   if (mem->is_vram) {
      uint8_t kind = va->base.pte_kind ? va->base.pte_kind : mem->pte_kind;
      ok = dev->api->VmMapVram(dev->ctx_h, gpu_va, mem->vram_off + mem_offset_B,
                               range_B, kind, flags) != 0;
      if (!ok) {
         fprintf(stderr, "nvkmd_petra: VmMapVram FAILED (va=0x%llx off=0x%llx sz=%llu kind=0x%x)\n",
                 (unsigned long long)gpu_va, (unsigned long long)(mem->vram_off + mem_offset_B),
                 (unsigned long long)range_B, (unsigned)kind);
      }
   } else {
      uint64_t uva = (uint64_t)(uintptr_t)((uint8_t *)mem->host_ptr + (size_t)mem_offset_B);
      ok = dev->api->VmMapUser(dev->ctx_h, gpu_va, uva, range_B, flags | PETRANV_VM_COHERENT) != 0;
      if (!ok) {
         fprintf(stderr, "nvkmd_petra: VmMapUser FAILED (va=0x%llx uva=0x%llx sz=%llu)\n",
                 (unsigned long long)gpu_va, (unsigned long long)uva, (unsigned long long)range_B);
      }
   }
   if (!ok) {
      /* Restore sparse/PRT PTEs if a rebind fails on a sparse VA so subsequent accesses don't fault. */
      if (va->base.flags & NVKMD_VA_SPARSE)
         (void)dev->api->VmMapVram(dev->ctx_h, gpu_va, 0, range_B, 0, PETRANV_VM_SPARSE);
      return vk_error(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   va->ever_mapped = true;
   return VK_SUCCESS;
}

static VkResult
nvkmd_petra_va_unbind(struct nvkmd_va *_va,
                      struct vk_object_base *log_obj,
                      uint64_t va_offset_B,
                      uint64_t range_B)
{
   struct nvkmd_petra_va *va = nvkmd_petra_va(_va);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_va->dev);
   uint64_t gpu_va = va->base.addr + va_offset_B;

   dev->api->VmUnmap(dev->ctx_h, gpu_va, range_B);
   if (va->base.flags & NVKMD_VA_SPARSE) {
      if (!dev->api->VmMapVram(dev->ctx_h, gpu_va, 0, range_B, 0, PETRANV_VM_SPARSE))
         return vk_error(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   return VK_SUCCESS;
}

const struct nvkmd_va_ops nvkmd_petra_va_ops = {
   .free     = nvkmd_petra_va_free,
   .bind_mem = nvkmd_petra_va_bind_mem,
   .unbind   = nvkmd_petra_va_unbind,
};

VkResult
nvkmd_petra_alloc_va(struct nvkmd_dev *_dev,
                     struct vk_object_base *log_obj,
                     enum nvkmd_va_flags flags, uint8_t pte_kind,
                     uint64_t size_B, uint64_t align_B,
                     uint64_t fixed_addr, struct nvkmd_va **va_out)
{
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_dev);
   uint64_t eff_align = MAX2(align_B, (uint64_t)_dev->pdev->bind_align_B);
   uint64_t eff_size  = align64(size_B, eff_align);

   struct nvkmd_petra_va *va = CALLOC_STRUCT(nvkmd_petra_va);
   if (!va)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult res = alloc_heap_addr(dev, log_obj, flags, eff_size, eff_align,
                                  fixed_addr, &va->base.addr);
   if (res != VK_SUCCESS) {
      FREE(va);
      return res;
   }

   va->base.ops      = &nvkmd_petra_va_ops;
   va->base.dev      = _dev;
   va->base.flags    = flags;
   va->base.pte_kind = pte_kind;
   va->base.size_B   = eff_size;

   if (flags & NVKMD_VA_SPARSE) {
      if (!dev->api->VmMapVram(dev->ctx_h, va->base.addr, 0, eff_size, 0, PETRANV_VM_SPARSE)) {
         free_heap_addr(dev, flags, va->base.addr, eff_size);
         FREE(va);
         return vk_error(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      }
      va->mapped_sparse = true;
      va->ever_mapped   = true;
   }

   *va_out = &va->base;
   return VK_SUCCESS;
}

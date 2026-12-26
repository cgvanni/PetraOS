/*
 * Copyright © 2026 PetraOS
 * SPDX-License-Identifier: MIT
 */

#include "radv_petra_winsys.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_math.h"

static uint64_t
petra_va_alloc(struct radv_petra_winsys *ws, uint64_t size, uint64_t align, bool is_32bit, uint64_t fixed_addr,
               bool *out_is_32bit)
{
   uint64_t va = 0;
   uint64_t use_align = MAX2(align, 4096ull);

   simple_mtx_lock(&ws->va_mtx);
   if (fixed_addr) {
      bool in_32 = (fixed_addr >= PETRA_VA32_BASE && fixed_addr + size <= PETRA_VA32_BASE + PETRA_VA32_SIZE);
      struct util_vma_heap *heap = in_32 ? &ws->va_heap_32 : &ws->va_heap_64;
      if (util_vma_heap_alloc_addr(heap, fixed_addr, size)) {
         va = fixed_addr;
         *out_is_32bit = in_32;
      }
   } else if (is_32bit) {
      va = util_vma_heap_alloc(&ws->va_heap_32, size, use_align);
      *out_is_32bit = true;
   } else {
      va = util_vma_heap_alloc(&ws->va_heap_64, size, use_align);
      *out_is_32bit = false;
   }
   simple_mtx_unlock(&ws->va_mtx);
   return va;
}

static void
petra_va_free(struct radv_petra_winsys *ws, uint64_t va, uint64_t size, bool is_32bit)
{
   if (!va || !size)
      return;
   simple_mtx_lock(&ws->va_mtx);
   util_vma_heap_free(is_32bit ? &ws->va_heap_32 : &ws->va_heap_64, va, size);
   simple_mtx_unlock(&ws->va_mtx);
}

static void
touch_host_pages(void *ptr, uint64_t size)
{
   volatile uint8_t *p = (volatile uint8_t *)ptr;
   for (uint64_t off = 0; off < size; off += 4096ull)
      p[off] = 0;
}

static VkResult
radv_petra_winsys_bo_create(struct radeon_winsys *_ws, uint64_t size, unsigned alignment,
                            enum radeon_bo_domain initial_domain, enum radeon_bo_flag flags, unsigned priority,
                            uint64_t replay_address, struct radeon_winsys_bo **out_bo)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(_ws);
   if (!size)
      size = 4096ull;

   uint64_t alloc_size = align64(size, 4096ull);
   uint64_t align_val = MAX2((uint64_t)alignment, 4096ull);
   if (!util_is_power_of_two_nonzero(align_val))
      align_val = util_next_power_of_two64(align_val);
   /* Align large VRAM BOs to GFX10.3 UTCL2 fragment sizes (2 MB / 256 KB / 64 KB)
    * so gpuvm_map_vram stamps large-page FRAG bits on both VA and PA. */
   if (!replay_address && (initial_domain & RADEON_DOMAIN_VRAM)) {
      if (alloc_size >= (2ull << 20))
         align_val = MAX2(align_val, 2ull << 20);
      else if (alloc_size >= (256ull << 10))
         align_val = MAX2(align_val, 256ull << 10);
      else if (alloc_size >= (64ull << 10))
         align_val = MAX2(align_val, 64ull << 10);
   }

   struct radv_petra_winsys_bo *bo = calloc(1, sizeof(*bo));
   if (!bo)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   simple_mtx_init(&bo->map_mtx, mtx_plain);
   bo->alloc_size = alloc_size;
   bo->base.size = size;
   bo->base.initial_domain = initial_domain;
   bo->base.is_local = true;
   bo->base.use_global_list = true;
   bo->base.obj_id = p_atomic_inc_return(&ws->next_obj_id);

   bool is_32bit = (flags & RADEON_FLAG_32BIT) != 0;
   uint64_t va = petra_va_alloc(ws, alloc_size, align_val, is_32bit, replay_address, &bo->is_va_32bit);
   if (!va) {
      simple_mtx_destroy(&bo->map_mtx);
      free(bo);
      return replay_address ? VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS : VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   bo->base.va = va;

   if (flags & RADEON_FLAG_VIRTUAL) {
      bo->base.is_virtual = true;
      *out_bo = &bo->base;
      return VK_SUCCESS;
   }

   /* VMID1 page table flags: always allow EXEC so shader/IB fetches work on GFX10.3. */
   uint64_t vm_flags = PETRAGPU_VM_EXE;
   if (!(flags & RADEON_FLAG_READ_ONLY))
      vm_flags |= PETRAGPU_VM_WRITE;

   bool want_vram = (initial_domain & RADEON_DOMAIN_VRAM) != 0;
   bool allow_gtt = (initial_domain & RADEON_DOMAIN_GTT) != 0;
   bool no_cpu_access = (flags & RADEON_FLAG_NO_CPU_ACCESS) != 0;

   /* Any VRAM BO without RADEON_FLAG_NO_CPU_ACCESS may be CPU-mapped via bo_map
    * (e.g., RADV shader arenas omit RADEON_FLAG_CPU_ACCESS unless invisible VRAM is used).
    * Since PetraOS does not migrate BOs between invisible and BAR0-visible VRAM on map,
    * place potentially CPU-mappable VRAM BOs in BAR0-visible VRAM (or GTT if allowed). */
   bool need_vis_vram = !no_cpu_access;
   bool try_vram = want_vram && !(allow_gtt && need_vis_vram);

   if (try_vram) {
      uint64_t alloc_flags = need_vis_vram ? PETRAGPU_ALLOC_VRAM_VIS : 0ull;
      uint64_t vram_off = 0;
      if (ws->api->AllocVramEx(ws->ctx_handle, alloc_size, align_val, alloc_flags, &vram_off)) {
         uint64_t vram_vm_flags = vm_flags;
         /* Mesa 25.x uses RADEON_FLAG_GL2_BYPASS (renamed from RADEON_FLAG_VA_UNCACHED)
            for VkEvent, DEVICE_UNCACHED_AMD, and hang-trace BOs. */
         if (flags & RADEON_FLAG_GL2_BYPASS)
            vram_vm_flags |= PETRAGPU_VM_UC;
         if (!ws->api->VmMapVram(ws->ctx_handle, va, vram_off, alloc_size, vram_vm_flags)) {
            ws->api->FreeVram(ws->ctx_handle, vram_off);
            goto fail_va;
         }
         bo->vram_off = vram_off;
         bo->is_vram = true;
         bo->is_vram_vis = (alloc_flags & PETRAGPU_ALLOC_VRAM_VIS) != 0;
         bo->is_vm_mapped = true;
         bo->base.vram_no_cpu_access = !bo->is_vram_vis;
         bo->base.initial_domain = RADEON_DOMAIN_VRAM;

         p_atomic_add(&ws->allocated_vram, alloc_size);
         if (bo->is_vram_vis)
            p_atomic_add(&ws->allocated_vram_vis, alloc_size);

         *out_bo = &bo->base;
         return VK_SUCCESS;
      }

      /* Fall back to GTT if VRAM pool is exhausted (matches upstream RADV on non-ReBAR GPUs). */
   }

   /* GTT allocation: page-aligned snooped host RAM mapped into VMID1.
    * Match upstream radv_amdgpu_bo (Mesa 25.x): set UC (GL2 bypass) when
    * RADEON_FLAG_GL2_BYPASS is requested (renamed from RADEON_FLAG_VA_UNCACHED in
    * Mesa 25.x; used by command buffers, query pools, VkEvent, and DEVICE_UNCACHED_AMD).
    * Normal GTT buffers cache in GL2/MALL within a submit and stay coherent across
    * submits via GFX0 ACQUIRE_MEM / RELEASE_MEM. */
   if (alloc_size > (uint64_t)SIZE_MAX)
      goto fail_va;
   void *host_ptr = VirtualAlloc(NULL, (SIZE_T)alloc_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
   if (!host_ptr)
      goto fail_va;

   touch_host_pages(host_ptr, alloc_size);

   uint64_t gtt_vm_flags = vm_flags | ((flags & RADEON_FLAG_GL2_BYPASS) ? PETRAGPU_VM_UC : 0ull);
   if (!ws->api->VmMapUser(ws->ctx_handle, va, (uint64_t)(uintptr_t)host_ptr, alloc_size, gtt_vm_flags)) {
      VirtualFree(host_ptr, 0, MEM_RELEASE);
      goto fail_va;
   }

   bo->host_ptr = host_ptr;
   bo->is_vram = false;
   bo->is_vram_vis = false;
   bo->is_host_owned = true;
   bo->is_vm_mapped = true;
   bo->base.vram_no_cpu_access = false;
   bo->base.initial_domain = RADEON_DOMAIN_GTT;

   p_atomic_add(&ws->allocated_gtt, alloc_size);

   *out_bo = &bo->base;
   return VK_SUCCESS;

fail_va:
   petra_va_free(ws, va, alloc_size, bo->is_va_32bit);
   simple_mtx_destroy(&bo->map_mtx);
   free(bo);
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

static VkResult
radv_petra_winsys_bo_from_ptr(struct radeon_winsys *_ws, void *pointer, uint64_t size, unsigned priority,
                              struct radeon_winsys_bo **out_bo)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(_ws);
   if (!pointer || !size || ((uintptr_t)pointer & 0xFFFu))
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   uint64_t alloc_size = align64(size, 4096ull);
   struct radv_petra_winsys_bo *bo = calloc(1, sizeof(*bo));
   if (!bo)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   simple_mtx_init(&bo->map_mtx, mtx_plain);
   bo->alloc_size = alloc_size;
   bo->base.size = size;
   bo->base.initial_domain = RADEON_DOMAIN_GTT;
   bo->base.is_local = true;
   bo->base.use_global_list = true;
   bo->base.obj_id = p_atomic_inc_return(&ws->next_obj_id);

   uint64_t va = petra_va_alloc(ws, alloc_size, 4096ull, false, 0, &bo->is_va_32bit);
   if (!va) {
      simple_mtx_destroy(&bo->map_mtx);
      free(bo);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   uint64_t vm_flags = PETRAGPU_VM_WRITE | PETRAGPU_VM_EXE | PETRAGPU_VM_UC;
   if (!ws->api->VmMapUser(ws->ctx_handle, va, (uint64_t)(uintptr_t)pointer, alloc_size, vm_flags)) {
      petra_va_free(ws, va, alloc_size, bo->is_va_32bit);
      simple_mtx_destroy(&bo->map_mtx);
      free(bo);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   bo->base.va = va;
   bo->host_ptr = pointer;
   bo->is_vram = false;
   bo->is_host_owned = false;
   bo->is_vm_mapped = true;

   p_atomic_add(&ws->allocated_gtt, alloc_size);
   *out_bo = &bo->base;
   return VK_SUCCESS;
}

static void
radv_petra_bo_destroy_now(struct radv_petra_winsys *ws, struct radv_petra_winsys_bo *bo)
{
   bool va_unmapped = true;

   if (bo->is_vram) {
      simple_mtx_lock(&bo->map_mtx);
      if (bo->host_ptr) {
         ws->api->UnmapVram(ws->ctx_handle, (uint64_t)(uintptr_t)bo->host_ptr);
         bo->host_ptr = NULL;
         if (bo->map_count > 0)
            p_atomic_dec(&ws->vram_mapped_count);
         bo->map_count = 0;
      }
      simple_mtx_unlock(&bo->map_mtx);

      if (bo->is_vm_mapped)
         va_unmapped = ws->api->VmUnmap(ws->ctx_handle, bo->base.va, bo->alloc_size) != 0;

      ws->api->FreeVram(ws->ctx_handle, bo->vram_off);
      p_atomic_add(&ws->allocated_vram, -(int64_t)bo->alloc_size);
      if (bo->is_vram_vis)
         p_atomic_add(&ws->allocated_vram_vis, -(int64_t)bo->alloc_size);
   } else if (!bo->base.is_virtual) {
      if (bo->is_vm_mapped)
         va_unmapped = ws->api->VmUnmap(ws->ctx_handle, bo->base.va, bo->alloc_size) != 0;

      if (va_unmapped && bo->is_host_owned && bo->host_ptr)
         VirtualFree(bo->host_ptr, 0, MEM_RELEASE);

      p_atomic_add(&ws->allocated_gtt, -(int64_t)bo->alloc_size);
   }

   if (va_unmapped)
      petra_va_free(ws, bo->base.va, bo->alloc_size, bo->is_va_32bit);
   simple_mtx_destroy(&bo->map_mtx);
   free(bo);
}

void
radv_petra_bo_gc(struct radv_petra_winsys *ws, bool wait_all)
{
   struct list_head to_free;
   list_inithead(&to_free);

   if (wait_all) {
      simple_mtx_lock(&ws->submit_mtx);
      uint64_t f0 = ws->last_fence[0];
      uint64_t f1 = ws->last_fence[1];
      simple_mtx_unlock(&ws->submit_mtx);

      uint64_t deadline = os_time_get_nano() + 10000000000ull;
      if (f0)
         radv_petra_fence_wait(ws, f0, deadline);
      if (f1)
         radv_petra_fence_wait(ws, f1, deadline);
   }

   simple_mtx_lock(&ws->deferred_mtx);
   list_for_each_entry_safe(struct radv_petra_winsys_bo, bo, &ws->deferred_bos, deferred_link) {
      if (wait_all || (radv_petra_fence_is_complete(ws, bo->retire_fence[0]) &&
                       radv_petra_fence_is_complete(ws, bo->retire_fence[1]))) {
         list_del(&bo->deferred_link);
         list_addtail(&bo->deferred_link, &to_free);
      }
   }
   simple_mtx_unlock(&ws->deferred_mtx);

   list_for_each_entry_safe(struct radv_petra_winsys_bo, bo, &to_free, deferred_link) {
      list_del(&bo->deferred_link);
      radv_petra_bo_destroy_now(ws, bo);
   }
}

static void
radv_petra_winsys_bo_destroy(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(_ws);
   struct radv_petra_winsys_bo *bo = radv_petra_winsys_bo(_bo);

   simple_mtx_lock(&ws->submit_mtx);
   uint64_t f0 = ws->last_fence[0];
   uint64_t f1 = ws->last_fence[1];
   simple_mtx_unlock(&ws->submit_mtx);

   if (!bo->is_vm_mapped || (radv_petra_fence_is_complete(ws, f0) && radv_petra_fence_is_complete(ws, f1))) {
      radv_petra_bo_destroy_now(ws, bo);
      return;
   }

   /* Defer VM unmap/free until in-flight GPU work finishes so preamble/ring swaps never fault. */
   bo->retire_fence[0] = f0;
   bo->retire_fence[1] = f1;
   simple_mtx_lock(&ws->deferred_mtx);
   list_addtail(&bo->deferred_link, &ws->deferred_bos);
   simple_mtx_unlock(&ws->deferred_mtx);
}

static void *
radv_petra_winsys_bo_map(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, bool use_fixed_addr, void *fixed_addr)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(_ws);
   struct radv_petra_winsys_bo *bo = radv_petra_winsys_bo(_bo);

   if (use_fixed_addr || bo->base.is_virtual)
      return NULL;

   if (!bo->is_vram)
      return bo->host_ptr;

   if (!bo->is_vram_vis)
      return NULL;

   simple_mtx_lock(&bo->map_mtx);
   if (bo->map_count == 0) {
      uint64_t uva = 0;
      if (!ws->api->MapVram(ws->ctx_handle, bo->vram_off, bo->alloc_size, &uva) || !uva) {
         simple_mtx_unlock(&bo->map_mtx);
         return NULL;
      }
      bo->host_ptr = (void *)(uintptr_t)uva;
      p_atomic_inc(&ws->vram_mapped_count);
   }
   bo->map_count++;
   void *ptr = bo->host_ptr;
   simple_mtx_unlock(&bo->map_mtx);
   return ptr;
}

static void
radv_petra_winsys_bo_unmap(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, bool replace)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(_ws);
   struct radv_petra_winsys_bo *bo = radv_petra_winsys_bo(_bo);

   if (!bo->is_vram)
      return;

   simple_mtx_lock(&bo->map_mtx);
   if (bo->map_count > 0) {
      bo->map_count--;
      if (bo->map_count == 0 && bo->host_ptr) {
         ws->api->UnmapVram(ws->ctx_handle, (uint64_t)(uintptr_t)bo->host_ptr);
         bo->host_ptr = NULL;
         p_atomic_dec(&ws->vram_mapped_count);
      }
   }
   simple_mtx_unlock(&bo->map_mtx);
}

static VkResult
radv_petra_winsys_bo_from_fd(struct radeon_winsys *_ws, int fd, unsigned priority, struct radeon_winsys_bo **out_bo,
                             uint64_t *alloc_size)
{
   return VK_ERROR_INVALID_EXTERNAL_HANDLE;
}

static bool
radv_petra_winsys_bo_get_fd(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, int *fd)
{
   return false;
}

static bool
radv_petra_winsys_bo_get_flags_from_fd(struct radeon_winsys *_ws, int fd, enum radeon_bo_domain *domains,
                                       enum radeon_bo_flag *flags)
{
   return false;
}

static void
radv_petra_winsys_bo_set_metadata(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, struct radeon_bo_metadata *md)
{
   struct radv_petra_winsys_bo *bo = radv_petra_winsys_bo(_bo);
   bo->md = *md;
}

static void
radv_petra_winsys_bo_get_metadata(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, struct radeon_bo_metadata *md)
{
   struct radv_petra_winsys_bo *bo = radv_petra_winsys_bo(_bo);
   *md = bo->md;
}

static VkResult
radv_petra_winsys_bo_virtual_bind(struct radeon_winsys *_ws, struct radeon_winsys_bo *parent, uint64_t offset,
                                  uint64_t size, struct radeon_winsys_bo *bo, uint64_t bo_offset)
{
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static VkResult
radv_petra_winsys_bo_make_resident(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, bool resident)
{
   return VK_SUCCESS;
}

static bool
radv_petra_winsys_bo_wait_for_idle(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(_ws);
   simple_mtx_lock(&ws->submit_mtx);
   uint64_t f0 = ws->last_fence[0];
   uint64_t f1 = ws->last_fence[1];
   simple_mtx_unlock(&ws->submit_mtx);

   uint64_t deadline = os_time_get_nano() + 10000000000ull;
   if (f0 && radv_petra_fence_wait(ws, f0, deadline) != VK_SUCCESS)
      return false;
   if (f1 && radv_petra_fence_wait(ws, f1, deadline) != VK_SUCCESS)
      return false;
   return true;
}

void
radv_petra_bo_init_functions(struct radv_petra_winsys *ws)
{
   ws->base.buffer_create = radv_petra_winsys_bo_create;
   ws->base.buffer_destroy = radv_petra_winsys_bo_destroy;
   ws->base.buffer_map = radv_petra_winsys_bo_map;
   ws->base.buffer_unmap = radv_petra_winsys_bo_unmap;
   ws->base.buffer_from_ptr = radv_petra_winsys_bo_from_ptr;
   ws->base.buffer_from_fd = radv_petra_winsys_bo_from_fd;
   ws->base.buffer_get_fd = radv_petra_winsys_bo_get_fd;
   ws->base.buffer_get_flags_from_fd = radv_petra_winsys_bo_get_flags_from_fd;
   ws->base.buffer_set_metadata = radv_petra_winsys_bo_set_metadata;
   ws->base.buffer_get_metadata = radv_petra_winsys_bo_get_metadata;
   ws->base.buffer_virtual_bind = radv_petra_winsys_bo_virtual_bind;
   ws->base.buffer_make_resident = radv_petra_winsys_bo_make_resident;
   ws->base.bo_wait_for_idle = radv_petra_winsys_bo_wait_for_idle;
}

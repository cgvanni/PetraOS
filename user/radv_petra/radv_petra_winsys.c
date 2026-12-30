/*
 * Copyright © 2026 PetraOS
 * SPDX-License-Identifier: MIT
 */

#include "radv_petra_winsys.h"
#include "radv_petra_winsys_public.h"

#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ac_linux_drm.h"
#include "addrlib/src/amdgpu_asic_addr.h"
#include "tools/radv_debug.h"
#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "vk_sync_dummy.h"

static simple_mtx_t s_api_mtx = SIMPLE_MTX_INITIALIZER;
static struct petra_gpu_api s_api;

const struct petra_gpu_api *
radv_petra_load_api(void)
{
   simple_mtx_lock(&s_api_mtx);
   if (s_api.loaded) {
      simple_mtx_unlock(&s_api_mtx);
      return &s_api;
   }

   HMODULE mod = LoadLibraryA("petragpu.dll");
   if (!mod) {
      simple_mtx_unlock(&s_api_mtx);
      return NULL;
   }

#define LOAD_FN(name)                                                                                                  \
   do {                                                                                                                \
      s_api.name = (void *)GetProcAddress(mod, "PetraGpu" #name);                                                      \
      if (!s_api.name) {                                                                                               \
         fprintf(stderr, "radv/petra: missing export PetraGpu%s in petragpu.dll\n", #name);                            \
         memset(&s_api, 0, sizeof(s_api));                                                                             \
         simple_mtx_unlock(&s_api_mtx);                                                                                \
         return NULL;                                                                                                  \
      }                                                                                                                \
   } while (0)

   LOAD_FN(GetHwInfo);
   LOAD_FN(CreateVmContext);
   LOAD_FN(DestroyContext);
   LOAD_FN(AllocVramEx);
   LOAD_FN(FreeVram);
   LOAD_FN(MapVram);
   LOAD_FN(UnmapVram);
   LOAD_FN(VmMapVram);
   LOAD_FN(VmMapUser);
   LOAD_FN(VmUnmap);
   LOAD_FN(SubmitCs);
   LOAD_FN(WaitFenceEx);
   LOAD_FN(MapFence);
   LOAD_FN(QueryFault);
#undef LOAD_FN

   /* Optional zero-copy VRAM swapchain present (available on PetraOS 0.5+ GPU compositor). */
   s_api.PresentWindow = (void *)GetProcAddress(mod, "PetraGpuPresentWindow");

   s_api.loaded = true;
   simple_mtx_unlock(&s_api_mtx);
   return &s_api;
}

static inline bool
radv_petra_fence_poll_user(struct radv_petra_winsys *ws, uint64_t fence)
{
   if (!ws || !ws->fence_page)
      return false;
   uint64_t seq = fence & 0x3FFFFFFFFFFFFFFFull;
   uint64_t done = 0;
   if (fence & PETRAGPU_FENCE_GFX_FLAG)
      done = *(volatile uint64_t *)(ws->fence_page + PETRAGPU_FENCE_GFX_OFF);
   else if (fence & PETRAGPU_FENCE_MEC_FLAG)
      done = *(volatile uint64_t *)(ws->fence_page + PETRAGPU_FENCE_MEC_OFF);
   else
      return false;
   return done >= seq;
}

bool
radv_petra_fence_is_complete(struct radv_petra_winsys *ws, uint64_t fence)
{
   if (!ws || !fence)
      return true;

   if (ws->fence_page) {
      if (radv_petra_fence_poll_user(ws, fence))
         return true;
      /* User fence page is authoritative for live GFX/MEC fences; avoid a BKL syscall on poll. */
      if (fence & (PETRAGPU_FENCE_GFX_FLAG | PETRAGPU_FENCE_MEC_FLAG))
         return false;
   }

   return ws->api->WaitFenceEx(ws->ctx_handle, fence, 0) != 0;
}

static uint64_t
radv_petra_read_fence_progress(struct radv_petra_winsys *ws, uint64_t fence)
{
   if (!ws || !ws->fence_page)
      return 0;
   if (fence & PETRAGPU_FENCE_GFX_FLAG)
      return *(volatile uint64_t *)(ws->fence_page + PETRAGPU_FENCE_GFX_OFF);
   if (fence & PETRAGPU_FENCE_MEC_FLAG)
      return *(volatile uint64_t *)(ws->fence_page + PETRAGPU_FENCE_MEC_OFF);
   return *(volatile uint32_t *)(ws->fence_page + PETRAGPU_FENCE_SDMA_OFF);
}

VkResult
radv_petra_fence_wait(struct radv_petra_winsys *ws, uint64_t fence, uint64_t abs_timeout_ns)
{
   if (!ws || !fence)
      return VK_SUCCESS;

   /* Fast user-space check: skip kernel WaitFenceEx(0) unless CPU BAR0 VRAM is mapped
    * (host-RAM GTT BOs are PCIe-snooped and never need HDP invalidation). */
   if (radv_petra_fence_is_complete(ws, fence)) {
      if (p_atomic_read(&ws->vram_mapped_count) > 0)
         ws->api->WaitFenceEx(ws->ctx_handle, fence, 0);
      return VK_SUCCESS;
   }

   if (abs_timeout_ns == 0)
      return VK_TIMEOUT;

   /* Brief user-space spin on the mapped fence page (~150 us) to catch fast submits
    * without entering the kernel or taking the BKL. */
   if (ws->fence_page && (fence & (PETRAGPU_FENCE_GFX_FLAG | PETRAGPU_FENCE_MEC_FLAG))) {
      uint64_t spin_start = os_time_get_nano();
      uint64_t spin_end = spin_start + 150000ull;
      if (abs_timeout_ns < spin_end)
         spin_end = abs_timeout_ns;
      for (;;) {
         for (int k = 0; k < 32; k++) {
            _mm_pause();
            if (radv_petra_fence_poll_user(ws, fence)) {
               if (p_atomic_read(&ws->vram_mapped_count) > 0)
                  ws->api->WaitFenceEx(ws->ctx_handle, fence, 0);
               return VK_SUCCESS;
            }
         }
         if (os_time_get_nano() >= spin_end)
            break;
      }
      if (os_time_get_nano() >= abs_timeout_ns) {
         if (radv_petra_fence_poll_user(ws, fence)) {
            if (p_atomic_read(&ws->vram_mapped_count) > 0)
               ws->api->WaitFenceEx(ws->ctx_handle, fence, 0);
            return VK_SUCCESS;
         }
         return VK_TIMEOUT;
      }
   }

   uint64_t last_progress = radv_petra_read_fence_progress(ws, fence);
   uint64_t stall_ms = 0;

   for (;;) {
      uint64_t now = os_time_get_nano();
      if (now >= abs_timeout_ns) {
         if (radv_petra_fence_is_complete(ws, fence)) {
            if (p_atomic_read(&ws->vram_mapped_count) > 0)
               ws->api->WaitFenceEx(ws->ctx_handle, fence, 0);
            return VK_SUCCESS;
         }
         return VK_TIMEOUT;
      }

      uint64_t diff_ns = abs_timeout_ns - now;
      uint64_t total_rem_ms = (diff_ns > UINT64_MAX - 999999ull)
         ? (diff_ns / 1000000ull)
         : ((diff_ns + 999999ull) / 1000000ull);
      bool escalated = false;
      uint64_t rem_ms;
      if (abs_timeout_ns == UINT64_MAX && stall_ms >= 10000ull) {
         /* Infinite wait: escalate once to a 30 s kernel wait so a hung ring triggers kernel
          * ring failure and VK_ERROR_DEVICE_LOST instead of spinning forever on 5 s chunks. */
         rem_ms = 30000ull;
         escalated = true;
      } else {
         rem_ms = (total_rem_ms > 5000ull) ? 5000ull : total_rem_ms;
         if (rem_ms == 0)
            rem_ms = 1;
      }

      uint64_t t0 = os_time_get_nano();
      if (ws->api->WaitFenceEx(ws->ctx_handle, fence, rem_ms))
         return VK_SUCCESS;
      uint64_t elapsed_ms = (os_time_get_nano() - t0) / 1000000ull;

      if (escalated)
         return VK_ERROR_DEVICE_LOST;

      /* If the kernel returned failure immediately on a >= 100 ms wait, the ring is marked failed. */
      if (rem_ms >= 100ull && elapsed_ms * 2ull < rem_ms)
         return VK_ERROR_DEVICE_LOST;

      uint64_t cur_progress = radv_petra_read_fence_progress(ws, fence);
      if (cur_progress > last_progress) {
         last_progress = cur_progress;
         stall_ms = 0;
      } else {
         stall_ms += elapsed_ms ? elapsed_ms : rem_ms;
      }

      if (os_time_get_nano() >= abs_timeout_ns)
         return VK_TIMEOUT;
   }
}

/* --------------------------------------------------- Petra binary vk_sync */

static struct radv_petra_sync *
to_petra_sync(struct vk_sync *sync)
{
   return container_of(sync, struct radv_petra_sync, base);
}

static VkResult
radv_petra_sync_init(struct vk_device *device, struct vk_sync *vk_sync, uint64_t initial_value)
{
   struct radv_petra_sync *sync = to_petra_sync(vk_sync);
   simple_mtx_init(&sync->mtx, mtx_plain);
   sync->signaled = (initial_value != 0);
   sync->pending = false;
   sync->fence = 0;
   sync->ws = NULL;
   return VK_SUCCESS;
}

static void
radv_petra_sync_finish(struct vk_device *device, struct vk_sync *vk_sync)
{
   struct radv_petra_sync *sync = to_petra_sync(vk_sync);
   simple_mtx_destroy(&sync->mtx);
}

static VkResult
radv_petra_sync_signal(struct vk_device *device, struct vk_sync *vk_sync, uint64_t value)
{
   struct radv_petra_sync *sync = to_petra_sync(vk_sync);
   simple_mtx_lock(&sync->mtx);
   sync->signaled = true;
   sync->pending = false;
   sync->fence = 0;
   sync->ws = NULL;
   simple_mtx_unlock(&sync->mtx);
   return VK_SUCCESS;
}

static VkResult
radv_petra_sync_reset(struct vk_device *device, struct vk_sync *vk_sync)
{
   struct radv_petra_sync *sync = to_petra_sync(vk_sync);
   simple_mtx_lock(&sync->mtx);
   sync->signaled = false;
   sync->pending = false;
   sync->fence = 0;
   sync->ws = NULL;
   simple_mtx_unlock(&sync->mtx);
   return VK_SUCCESS;
}

static VkResult
radv_petra_sync_move(struct vk_device *device, struct vk_sync *vk_dst, struct vk_sync *vk_src)
{
   struct radv_petra_sync *dst = to_petra_sync(vk_dst);
   struct radv_petra_sync *src = to_petra_sync(vk_src);
   if (dst == src)
      return VK_SUCCESS;

   if ((uintptr_t)dst < (uintptr_t)src) {
      simple_mtx_lock(&dst->mtx);
      simple_mtx_lock(&src->mtx);
   } else {
      simple_mtx_lock(&src->mtx);
      simple_mtx_lock(&dst->mtx);
   }

   dst->signaled = src->signaled;
   dst->pending = src->pending;
   dst->fence = src->fence;
   dst->ws = src->ws;

   src->signaled = false;
   src->pending = false;
   src->fence = 0;
   src->ws = NULL;

   simple_mtx_unlock(&src->mtx);
   simple_mtx_unlock(&dst->mtx);
   return VK_SUCCESS;
}

void
radv_petra_sync_attach_fence(struct vk_sync *vk_sync, struct radv_petra_winsys *ws, uint64_t fence)
{
   if (!vk_sync || vk_sync->type == &vk_sync_dummy_type)
      return;

   struct radv_petra_sync *sync = to_petra_sync(vk_sync);
   simple_mtx_lock(&sync->mtx);
   if (fence) {
      sync->signaled = false;
      sync->pending = true;
      sync->fence = fence;
      sync->ws = ws;
   } else {
      sync->signaled = true;
      sync->pending = false;
      sync->fence = 0;
      sync->ws = NULL;
   }
   simple_mtx_unlock(&sync->mtx);
}

static VkResult
radv_petra_sync_wait(struct vk_device *device, struct vk_sync *vk_sync, uint64_t wait_value,
                     enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   struct radv_petra_sync *sync = to_petra_sync(vk_sync);
   unsigned spins = 0;

   for (;;) {
      simple_mtx_lock(&sync->mtx);
      bool signaled = sync->signaled;
      bool pending = sync->pending;
      uint64_t fence = sync->fence;
      struct radv_petra_winsys *ws = sync->ws;
      simple_mtx_unlock(&sync->mtx);

      if (signaled)
         return VK_SUCCESS;

      if (pending) {
         if (wait_flags & VK_SYNC_WAIT_PENDING)
            return VK_SUCCESS;

         VkResult r = radv_petra_fence_wait(ws, fence, abs_timeout_ns);
         if (r == VK_SUCCESS) {
            simple_mtx_lock(&sync->mtx);
            if (sync->pending && sync->fence == fence) {
               sync->signaled = true;
               sync->pending = false;
            }
            simple_mtx_unlock(&sync->mtx);
         }
         return r;
      }

      if (abs_timeout_ns == 0 || os_time_get_nano() >= abs_timeout_ns)
         return VK_TIMEOUT;

      if (spins < 64u) {
         _mm_pause();
         spins++;
      } else if (spins < 72u) {
         SwitchToThread();
         spins++;
      } else {
         Sleep(1);
      }
   }
}

static VkResult
radv_petra_sync_wait_many(struct vk_device *device, uint32_t wait_count, const struct vk_sync_wait *waits,
                          enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   if (wait_count == 0)
      return VK_SUCCESS;

   if (wait_count == 1)
      return radv_petra_sync_wait(device, waits[0].sync, waits[0].wait_value, wait_flags, abs_timeout_ns);

   if (!(wait_flags & VK_SYNC_WAIT_ANY)) {
      for (uint32_t i = 0; i < wait_count; i++) {
         VkResult r = radv_petra_sync_wait(device, waits[i].sync, waits[i].wait_value, wait_flags, abs_timeout_ns);
         if (r != VK_SUCCESS)
            return r;
      }
      return VK_SUCCESS;
   }

   unsigned spins = 0;
   for (;;) {
      for (uint32_t i = 0; i < wait_count; i++) {
         VkResult r = radv_petra_sync_wait(device, waits[i].sync, waits[i].wait_value, wait_flags, 0);
         if (r == VK_SUCCESS)
            return VK_SUCCESS;
         if (r != VK_TIMEOUT)
            return r;
      }

      if (abs_timeout_ns == 0 || os_time_get_nano() >= abs_timeout_ns)
         return VK_TIMEOUT;

      if (spins < 64u) {
         _mm_pause();
         spins++;
      } else if (spins < 72u) {
         SwitchToThread();
         spins++;
      } else {
         Sleep(1);
      }
   }
}

VkResult
radv_petra_sync_wait_for_submit(struct vk_sync *vk_sync, uint32_t target_ring)
{
   if (!vk_sync || vk_sync->type == &vk_sync_dummy_type)
      return VK_SUCCESS;

   struct radv_petra_sync *sync = to_petra_sync(vk_sync);
   simple_mtx_lock(&sync->mtx);
   bool signaled = sync->signaled;
   bool pending = sync->pending;
   uint64_t fence = sync->fence;
   simple_mtx_unlock(&sync->mtx);

   if (signaled)
      return VK_SUCCESS;

   /* Submissions on the same hardware ring execute strictly FIFO, so no CPU stall is needed. */
   if (pending && fence) {
      uint32_t fence_ring = (fence & PETRAGPU_FENCE_MEC_FLAG) ? PETRAGPU_RING_MEC : PETRAGPU_RING_GFX;
      if (fence_ring == target_ring)
         return VK_SUCCESS;
   }

   return radv_petra_sync_wait(NULL, vk_sync, 0, VK_SYNC_WAIT_COMPLETE, OS_TIMEOUT_INFINITE);
}

void
radv_petra_init_sync_type(struct vk_sync_type *sync_type)
{
   memset(sync_type, 0, sizeof(*sync_type));
   sync_type->size = sizeof(struct radv_petra_sync);
   sync_type->features = VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_GPU_WAIT | VK_SYNC_FEATURE_GPU_MULTI_WAIT |
                         VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_RESET | VK_SYNC_FEATURE_CPU_SIGNAL |
                         VK_SYNC_FEATURE_WAIT_ANY | VK_SYNC_FEATURE_WAIT_PENDING;
   sync_type->init = radv_petra_sync_init;
   sync_type->finish = radv_petra_sync_finish;
   sync_type->signal = radv_petra_sync_signal;
   sync_type->reset = radv_petra_sync_reset;
   sync_type->move = radv_petra_sync_move;
   sync_type->wait = radv_petra_sync_wait;
   sync_type->wait_many = radv_petra_sync_wait_many;
}

/* --------------------------------------------------- Hardware info query */

VkResult
radv_petra_winsys_query_info(const BITSET_WORD *debug_flags, struct radeon_info *info, struct vk_sync_type *sync_type,
                             uint32_t *global_priority_mask)
{
   const struct petra_gpu_api *api = radv_petra_load_api();
   if (!api)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   PetraGpuHwInfoAbi hw;
   memset(&hw, 0, sizeof(hw));
   hw.size = sizeof(hw);
   if (!api->GetHwInfo(&hw, sizeof(hw)))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   memset(info, 0, sizeof(*info));

   info->pci.domain = 0;
   info->pci.bus = hw.pci_bus;
   info->pci.dev = hw.pci_dev;
   info->pci.func = hw.pci_func;
   info->pci.valid = true;

   bool gc_is_phoenix = (PETRAGPU_IP_MAJOR(hw.gc_ip_ver) == 11u &&
                         PETRAGPU_IP_MINOR(hw.gc_ip_ver) == 0u &&
                         (PETRAGPU_IP_REV(hw.gc_ip_ver) == 1u || PETRAGPU_IP_REV(hw.gc_ip_ver) == 4u));
   bool is_phoenix = gc_is_phoenix ||
                     hw.device_id == PCI_DEV_PHOENIX_1 || hw.device_id == PCI_DEV_PHOENIX_2 ||
                     hw.device_id == PCI_DEV_HAWK_POINT;
   bool is_phx2 = is_phoenix &&
                  (PETRAGPU_IP_REV(hw.gc_ip_ver) == 4u || hw.device_id == PCI_DEV_PHOENIX_2);

   /* Synthetic DRM structs fed to Mesa's own ac_fill_* helpers so every ASIC
    * bug workaround, compiler parameter, and tessellation/tiling limit is exact. */
   struct drm_amdgpu_info_device dev_info;
   memset(&dev_info, 0, sizeof(dev_info));
   dev_info.pci_rev = hw.pci_rev;
   dev_info.chip_rev = 0;
   dev_info.gpu_counter_freq = 100000u; /* 100 MHz SMUIO TSC */
   dev_info.pa_sc_tile_steering_override = 0u;
   dev_info.tcc_disabled_mask = 0u;
   dev_info.pte_fragment_size = 2u << 20;
   dev_info.gart_page_size = 4096u;
   dev_info.virtual_address_alignment = 4096u;
   dev_info.virtual_address_max = PETRA_VA64_BASE + PETRA_VA64_SIZE;
   dev_info.high_va_offset = PETRA_VA64_BASE;
   dev_info.high_va_max = PETRA_VA64_BASE + PETRA_VA64_SIZE;
   dev_info.sqc_inst_cache_size = 32u;
   dev_info.sqc_data_cache_size = 16u;
   dev_info.num_sqc_per_wgp = 1u;

   if (is_phoenix) {
      dev_info.device_id = hw.device_id ? hw.device_id : PCI_DEV_PHOENIX_1;
      dev_info.family = FAMILY_PHX;
      dev_info.external_rev = is_phx2 ? 0x80u : 0x01u;
      dev_info.ids_flags = AMDGPU_IDS_FLAGS_FUSION; /* APU unified memory */
      dev_info.max_engine_clock = hw.max_engine_clk_khz ? hw.max_engine_clk_khz : (is_phx2 ? 2500000u : 2700000u);
      dev_info.max_memory_clock = hw.max_memory_clk_khz ? hw.max_memory_clk_khz : 2800000u;
      dev_info.num_shader_engines = hw.num_se ? hw.num_se : 1u;
      dev_info.num_shader_arrays_per_engine = hw.num_sa_per_se ? hw.num_sa_per_se : 2u;
      dev_info.num_cu_per_sh = hw.max_cu_per_sh ? hw.max_cu_per_sh : 6u;
      dev_info.num_rb_pipes = 4u;
      {
         uint32_t dis = ((hw.rb_backend_disable | hw.user_rb_backend_disable) >> 16) & 0xFu;
         uint32_t enabled = (~dis) & 0xFu;
         dev_info.enabled_rb_pipes_mask = enabled ? enabled : 0xFu;
      }
      dev_info.num_tcc_blocks = 4u;
      dev_info.tcp_cache_size = 32u;
      dev_info.gl1c_cache_size = 256u;
      dev_info.gl2c_cache_size = hw.l2_cache_size ? (hw.l2_cache_size >> 10) : 2048u;
      dev_info.mall_size = (uint64_t)hw.l3_cache_size_mb << 20;
      dev_info.vram_type = AMDGPU_VRAM_TYPE_DDR5;
      dev_info.vram_bit_width = 128u;
      dev_info.num_shader_visible_vgprs = 1024u; /* gfx1103: 512 Wave64 VGPRs/SIMD = 1024 Wave32 */
      dev_info.pcie_gen = 4u;
      dev_info.pcie_num_lanes = 16u;

      uint32_t def_cu = is_phx2 ? 0x03u : 0x3Fu;
      for (unsigned se = 0; se < dev_info.num_shader_engines && se < 4u; se++) {
         for (unsigned sa = 0; sa < dev_info.num_shader_arrays_per_engine && sa < 2u; sa++) {
            dev_info.cu_bitmap[se][sa] = hw.cu_bitmap[se][sa] ? hw.cu_bitmap[se][sa] : def_cu;
         }
      }
   } else {
      dev_info.device_id = hw.device_id ? hw.device_id : PCI_DEV_NAVI21_XTX;
      dev_info.family = FAMILY_NV;
      dev_info.external_rev = 0x28u; /* Sienna Cichlid / Navi 21 A0 */
      dev_info.ids_flags = 0;        /* discrete GPU, no TMZ, no preemption */
      dev_info.max_engine_clock = hw.max_engine_clk_khz ? hw.max_engine_clk_khz : 2250000u;
      dev_info.max_memory_clock = hw.max_memory_clk_khz ? hw.max_memory_clk_khz : 1000000u;
      dev_info.num_shader_engines = hw.num_se ? hw.num_se : 4u;
      dev_info.num_shader_arrays_per_engine = hw.num_sa_per_se ? hw.num_sa_per_se : 2u;
      dev_info.num_cu_per_sh = hw.max_cu_per_sh ? hw.max_cu_per_sh : 10u;
      dev_info.num_rb_pipes = 16u;
      {
         /* CC_RB_BACKEND_DISABLE bits[23:16] hold disabled RB mask on GC 10.3.0. */
         uint32_t dis = ((hw.rb_backend_disable | hw.user_rb_backend_disable) >>
                         CC_RB_BACKEND_DISABLE__BACKEND_DISABLE__SHIFT) & 0xFFu;
         uint32_t enabled = 0xFFFFu;
         if (dis) {
            enabled = 0;
            for (unsigned i = 0; i < 16u; i++) {
               if (!(dis & (1u << (i & 7u))))
                  enabled |= (1u << i);
            }
         }
         dev_info.enabled_rb_pipes_mask = enabled;
      }
      dev_info.num_tcc_blocks = 16u;
      dev_info.tcp_cache_size = 16u;
      dev_info.gl1c_cache_size = 128u;
      dev_info.gl2c_cache_size = hw.l2_cache_size ? (hw.l2_cache_size >> 10) : 4096u;
      dev_info.mall_size = (uint64_t)(hw.l3_cache_size_mb ? hw.l3_cache_size_mb : 128u) << 20;
      dev_info.vram_type = AMDGPU_VRAM_TYPE_GDDR6;
      dev_info.vram_bit_width = 256u;
      dev_info.num_shader_visible_vgprs = 1024u; /* Wave32 VGPRs per SIMD (512 Wave64) */
      dev_info.pcie_gen = 3u;
      dev_info.pcie_num_lanes = 16u;

      for (unsigned se = 0; se < 4u; se++) {
         for (unsigned sa = 0; sa < 2u; sa++) {
            dev_info.cu_bitmap[se][sa] = hw.cu_bitmap[se][sa] ? hw.cu_bitmap[se][sa] : 0x3FFu;
         }
      }
   }

   struct drm_amdgpu_info_hw_ip gfx_ip;
   memset(&gfx_ip, 0, sizeof(gfx_ip));
   if (is_phoenix) {
      gfx_ip.hw_ip_version_major = 11;
      gfx_ip.hw_ip_version_minor = 0;
      gfx_ip.ip_discovery_version = hw.gc_ip_ver ? hw.gc_ip_ver : PETRAGPU_IP_VER(11u, 0u, is_phx2 ? 4u : 1u);
   } else {
      gfx_ip.hw_ip_version_major = 10;
      gfx_ip.hw_ip_version_minor = 3;
      gfx_ip.ip_discovery_version = (10u << 16) | (3u << 8) | 0u;
   }
   gfx_ip.ib_start_alignment = 256;
   gfx_ip.ib_size_alignment = 4;
   gfx_ip.available_rings = 1u;

   ac_fill_hw_ip_info(info, &dev_info, AMD_IP_GFX, &gfx_ip);
   info->ip[AMD_IP_GFX].num_instances = 1;

   struct drm_amdgpu_info_hw_ip comp_ip = gfx_ip;
   ac_fill_hw_ip_info(info, &dev_info, AMD_IP_COMPUTE, &comp_ip);
   info->ip[AMD_IP_COMPUTE].num_instances = 1;

   /* Do not expose SDMA / VCN queues to Vulkan yet; GFX0 + MEC0 cover all 3D + compute + transfer. */
   info->ip[AMD_IP_SDMA].num_queues = 0;

   info->is_amdgpu = true;
   info->drm_major = 3;
   info->drm_minor = 60;
   info->drm_patchlevel = 0;

   /* Report the actual CP firmware versions shipped for each GPU.
    * Phoenix (GC 11.0.1 / 11.0.4) runs F32 CP microcode (header v1.0,
    * PFP 0x6f = 111 < EVENT_WRITE_ZPASS_PFP_VERSION 1458), not RS64, so
    * RADV must emit EVENT_WRITE(PIXEL_PIPE_STAT_DUMP) instead of the
    * RS64-only PKT3_EVENT_WRITE_ZPASS packet for occlusion queries. */
   if (is_phoenix) {
      info->me_fw_version = 103;   /* gc_11_0_1/4_me.bin  (0x67) */
      info->me_fw_feature = 35;
      info->mec_fw_version = 70;   /* gc_11_0_1/4_mec.bin (0x46) */
      info->mec_fw_feature = 35;
      info->pfp_fw_version = 111;  /* gc_11_0_1/4_pfp.bin (0x6f) */
      info->pfp_fw_feature = 35;
   } else {
      info->me_fw_version = 64;    /* sienna_cichlid_me.bin  (0x40) */
      info->me_fw_feature = 44;
      info->mec_fw_version = 134;  /* sienna_cichlid_mec.bin (0x86) */
      info->mec_fw_feature = 44;
      info->pfp_fw_version = 109;  /* sienna_cichlid_pfp.bin (0x6d) */
      info->pfp_fw_feature = 44;
   }
   info->address32_hi = (uint32_t)(PETRA_VA32_BASE >> 32);

   if (!ac_identify_chip(info, &dev_info))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   if (is_phoenix) {
      snprintf(info->marketing_name, sizeof(info->marketing_name),
               is_phx2 ? "AMD Radeon 740M / Phoenix 2 (PetraOS)" : "AMD Radeon 780M / Phoenix (PetraOS)");
   } else {
      snprintf(info->marketing_name, sizeof(info->marketing_name),
               hw.live ? "AMD Radeon RX 6900 XT (PetraOS)" : "AMD Radeon RX 6900 XT (PetraOS Sim)");
   }

   struct drm_amdgpu_memory_info meminfo;
   memset(&meminfo, 0, sizeof(meminfo));
   meminfo.vram.total_heap_size = hw.vram_size ? hw.vram_size : (is_phoenix ? (512ull << 20) : (16ull << 30));
   meminfo.cpu_accessible_vram.total_heap_size = hw.vram_vis_size ? hw.vram_vis_size : (is_phoenix ? (368ull << 20) : (128ull << 20));
   meminfo.gtt.total_heap_size = hw.gart_size ? hw.gart_size : (512ull << 20);
   ac_fill_memory_info(info, &dev_info, &meminfo);

   info->has_vm_always_valid = true;
   /* Advertise KHR_timeline_semaphore / timelineSemaphore; radv_physical_device_try_create
    * wraps our binary syncobj_sync_type in Mesa's vk_sync_timeline emulation automatically. */
   info->has_timeline_syncobj = true;

   ac_fill_hw_info(info, &dev_info);

   struct amdgpu_gpu_info amdinfo;
   memset(&amdinfo, 0, sizeof(amdinfo));
   uint32_t def_gb_cfg = is_phoenix ? 0x00000042u : 0x00000444u;
   amdinfo.gb_addr_cfg = hw.gb_addr_config ? hw.gb_addr_config : def_gb_cfg;
   /* Validate PIPE_INTERLEAVE_SIZE == 256B before ac_fill_tiling_info's assert. */
   if (((amdinfo.gb_addr_cfg >> GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE__SHIFT) & 7u) != 0u)
      amdinfo.gb_addr_cfg = def_gb_cfg;
   ac_fill_tiling_info(info, &amdinfo);

   ac_fill_feature_info(info, &dev_info);
   info->has_sparse = false;
   info->has_sparse_image_3d = false;
   info->has_sparse_image_standard_3d = false;
   info->has_userptr = true;
   info->has_syncobj = true;
   info->has_fence_to_handle = false;
   info->kernel_has_modifiers = false;

   ac_fill_bug_info(info);
   /* Disable task/mesh gang shaders until dual-ring ACE+GFX sync is verified on hardware. */
   info->has_taskmesh_indirect0_bug = true;
   ac_fill_tess_info(info);
   ac_fill_compiler_info(info, &dev_info, false);

   if (info->gfx_level >= GFX11) {
      if (info->l3_cache_size_mb) {
         info->attribute_ring_size_per_se = 1400u * 1024u;
      } else if (info->l2_cache_size >= 2u * 1024u * 1024u) {
         info->attribute_ring_size_per_se = 768u * 1024u;
      } else {
         info->attribute_ring_size_per_se = info->l2_cache_size / 2u;
      }
      info->attribute_ring_size_per_se = align(info->attribute_ring_size_per_se, 64u * 1024u);
      info->pos_ring_offset = info->attribute_ring_size_per_se * info->max_se;
      info->prim_ring_offset = info->pos_ring_offset;
      info->total_attribute_pos_prim_ring_size = info->prim_ring_offset;
   }

   info->discardable_allows_big_page = info->gfx_level >= GFX10_3 && info->gfx_level < GFX12 &&
                                       info->has_dedicated_vram;
   info->scratch_wavesize_granularity_shift = info->gfx_level >= GFX11 ? 8 : 10;
   info->scratch_wavesize_granularity = BITFIELD_BIT(info->scratch_wavesize_granularity_shift);
   info->max_scratch_waves = MAX2(32u * info->max_good_cu_per_sa * info->max_sa_per_se * info->num_se, 32u);
   info->has_scratch_base_registers = (info->gfx_level >= GFX11);
   info->max_gflops = 128u * info->num_cu * info->max_gpu_freq_mhz / 1000u;
   info->memory_bandwidth_gbps = DIV_ROUND_UP(info->memory_freq_mhz_effective * info->memory_bus_width / 8u, 1000u);
   info->pcie_gen = dev_info.pcie_gen;
   info->pcie_num_lanes = dev_info.pcie_num_lanes;
   info->pcie_bandwidth_mbps = (uint32_t)(info->pcie_num_lanes * 0.985 * 1024.0);
   info->instr_prefetch_distance = 3;
   info->spi_cu_en = ~0u;
   info->se_tile_repeat = 32u * info->max_se;

   info->max_submitted_ibs[AMD_IP_GFX] = PETRA_MAX_IBS_PER_SUBMIT;
   info->max_submitted_ibs[AMD_IP_COMPUTE] = PETRA_MAX_IBS_PER_SUBMIT;

   radv_petra_init_sync_type(sync_type);
   *global_priority_mask = BITFIELD_BIT(RADEON_CTX_PRIORITY_MEDIUM);

   if (BITSET_TEST(debug_flags, RADV_DEBUG_STARTUP)) {
      fprintf(stderr, "radv/petra: detected %s (live=%u, GB_ADDR_CONFIG=0x%08x, %u CUs, %u RBs, VRAM=%u MB, VIS=%llu MB)\n",
              info->marketing_name, hw.live, info->gb_addr_config, info->num_cu, info->num_rb,
              info->vram_size_kb / 1024u, (unsigned long long)(info->vram_vis_size_kb / 1024ull));
   }

   return VK_SUCCESS;
}

/* --------------------------------------------------- Winsys methods */

static uint64_t
radv_petra_winsys_query_value(struct radeon_winsys *rws, enum radeon_value_id value)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(rws);
   switch (value) {
   case RADEON_ALLOCATED_VRAM:
   case RADEON_VRAM_USAGE:
      return p_atomic_read(&ws->allocated_vram);
   case RADEON_ALLOCATED_VRAM_VIS:
   case RADEON_VRAM_VIS_USAGE:
      return p_atomic_read(&ws->allocated_vram_vis);
   case RADEON_ALLOCATED_GTT:
   case RADEON_GTT_USAGE:
      return p_atomic_read(&ws->allocated_gtt);
   case RADEON_TIMESTAMP:
      return os_time_get_nano() / 10ull; /* 100 MHz synthetic counter */
   case RADEON_CURRENT_SCLK:
      return ws->info.max_gpu_freq_mhz;
   case RADEON_CURRENT_MCLK:
      return ws->info.memory_freq_mhz;
   default:
      return 0;
   }
}

static bool
radv_petra_winsys_read_registers(struct radeon_winsys *rws, unsigned reg_offset, unsigned num_registers, uint32_t *out)
{
   memset(out, 0, num_registers * sizeof(uint32_t));
   return false;
}

static bool
radv_petra_winsys_query_gpuvm_fault(struct radeon_winsys *rws, struct radv_winsys_gpuvm_fault_info *fault_info)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(rws);
   PetraGpuVmFaultAbi flt;
   memset(&flt, 0, sizeof(flt));
   if (!ws->api->QueryFault(ws->ctx_handle, &flt, 1) || !flt.status)
      return false;

   fault_info->addr = flt.fault_addr;
   fault_info->status = flt.status;
   fault_info->vmhub = 0;
   return true;
}

static int
radv_petra_winsys_get_fd(struct radeon_winsys *rws)
{
   return -1;
}

static struct util_sync_provider *
radv_petra_winsys_get_sync_provider(struct radeon_winsys *rws)
{
   return NULL;
}

static int
radv_petra_winsys_reserve_vmid(struct radeon_winsys *rws)
{
   return 0;
}

static void
radv_petra_winsys_unreserve_vmid(struct radeon_winsys *rws)
{
}

static void
radv_petra_winsys_dump_bo_ranges(struct radeon_winsys *rws, FILE *file)
{
}

static void
radv_petra_winsys_dump_bo_log(struct radeon_winsys *rws, FILE *file)
{
}

static void
radv_petra_winsys_destroy(struct radeon_winsys *rws)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(rws);

   radv_petra_bo_gc(ws, true);

   if (ws->ctx_handle) {
      PetraGpuVmFaultAbi flt;
      memset(&flt, 0, sizeof(flt));
      if (ws->live && ws->api->QueryFault(ws->ctx_handle, &flt, 1) && flt.status) {
         fprintf(stderr, "radv/petra: GPU VM_FAULT on destroy: status=0x%08x vmid=%u addr=0x%012llx\n",
                 flt.status, flt.vmid, (unsigned long long)flt.fault_addr);
      }
      ws->api->DestroyContext(ws->ctx_handle);
      ws->ctx_handle = 0;
   }

   util_vma_heap_finish(&ws->va_heap_32);
   util_vma_heap_finish(&ws->va_heap_64);
   simple_mtx_destroy(&ws->deferred_mtx);
   simple_mtx_destroy(&ws->va_mtx);
   simple_mtx_destroy(&ws->submit_mtx);
   free(ws);
}

VkResult
radv_petra_winsys_create(const struct radeon_info *info, const BITSET_WORD *debug_flags, uint64_t perftest_flags,
                         struct radeon_winsys **winsys)
{
   const struct petra_gpu_api *api = radv_petra_load_api();
   if (!api)
      return VK_ERROR_INITIALIZATION_FAILED;

   PetraGpuHwInfoAbi hw;
   memset(&hw, 0, sizeof(hw));
   hw.size = sizeof(hw);
   api->GetHwInfo(&hw, sizeof(hw));

   uint64_t ctx = api->CreateVmContext(0);
   if (!ctx) {
      fprintf(stderr, "radv/petra: PetraGpuCreateVmContext failed\n");
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   struct radv_petra_winsys *ws = calloc(1, sizeof(*ws));
   if (!ws) {
      api->DestroyContext(ctx);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   ws->api = api;
   ws->ctx_handle = ctx;
   ws->live = (hw.live != 0);
   memcpy(&ws->info, info, sizeof(ws->info));

   ws->chain_ib = !BITSET_TEST(debug_flags, RADV_DEBUG_NO_IB_CHAINING);
   ws->dump_ibs = BITSET_TEST(debug_flags, RADV_DEBUG_DUMP_IBS);

   uint64_t fence_uva = 0;
   if (api->MapFence(ctx, &fence_uva) && fence_uva)
      ws->fence_page = (volatile uint8_t *)(uintptr_t)fence_uva;

   simple_mtx_init(&ws->va_mtx, mtx_plain);
   simple_mtx_init(&ws->submit_mtx, mtx_plain);
   simple_mtx_init(&ws->deferred_mtx, mtx_plain);
   list_inithead(&ws->deferred_bos);
   util_vma_heap_init(&ws->va_heap_32, PETRA_VA32_BASE, PETRA_VA32_SIZE);
   ws->va_heap_32.alloc_high = false;
   util_vma_heap_init(&ws->va_heap_64, PETRA_VA64_BASE, PETRA_VA64_SIZE);
   ws->va_heap_64.alloc_high = false;

   ws->base.destroy = radv_petra_winsys_destroy;
   ws->base.query_value = radv_petra_winsys_query_value;
   ws->base.read_registers = radv_petra_winsys_read_registers;
   ws->base.query_gpuvm_fault = radv_petra_winsys_query_gpuvm_fault;
   ws->base.get_fd = radv_petra_winsys_get_fd;
   ws->base.get_sync_provider = radv_petra_winsys_get_sync_provider;
   ws->base.reserve_vmid = radv_petra_winsys_reserve_vmid;
   ws->base.unreserve_vmid = radv_petra_winsys_unreserve_vmid;
   ws->base.dump_bo_ranges = radv_petra_winsys_dump_bo_ranges;
   ws->base.dump_bo_log = radv_petra_winsys_dump_bo_log;

   radv_petra_bo_init_functions(ws);
   radv_petra_cs_init_functions(ws);

   *winsys = &ws->base;
   return VK_SUCCESS;
}

bool
radv_petra_wsi_can_present(struct radeon_winsys *rws, void *hwnd)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(rws);
   if (!ws || !ws->live || !ws->ctx_handle || !ws->api || !ws->api->PresentWindow || !hwnd)
      return false;

   PetraGpuPresentAbi d;
   memset(&d, 0, sizeof(d));
   d.size = sizeof(d);
   d.flags = PETRAGPU_PRESENT_QUERY;
   d.hwnd = (uint64_t)(uintptr_t)hwnd;
   return ws->api->PresentWindow(ws->ctx_handle, &d) != 0;
}

bool
radv_petra_wsi_mem_is_presentable(struct radeon_winsys *rws, struct radeon_winsys_bo *_bo)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(rws);
   struct radv_petra_winsys_bo *bo = radv_petra_winsys_bo(_bo);
   return ws && ws->live && bo && bo->is_vram;
}

bool
radv_petra_wsi_present_fenced(struct radeon_winsys *rws, struct radeon_winsys_bo *_bo, void *hwnd,
                              uint32_t width, uint32_t height, uint32_t row_pitch,
                              uint32_t format, bool vsync, bool premul_alpha,
                              struct vk_sync *vk_sync)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(rws);
   struct radv_petra_winsys_bo *bo = radv_petra_winsys_bo(_bo);
   if (!ws || !bo || !bo->is_vram || !ws->live || !ws->ctx_handle || !ws->api || !ws->api->PresentWindow || !hwnd)
      return false;

   uint64_t gfx_fence = 0;
   if (vk_sync && vk_sync->type != &vk_sync_dummy_type) {
      struct radv_petra_sync *sync = to_petra_sync(vk_sync);
      simple_mtx_lock(&sync->mtx);
      bool signaled = sync->signaled;
      bool pending = sync->pending;
      uint64_t fence = sync->fence;
      simple_mtx_unlock(&sync->mtx);

      /* If the blit submission is queued on a deferred vk_queue submit thread, wait until
       * it has been submitted to the ring and attached its hardware fence. */
      if (!signaled && !pending) {
         if (radv_petra_sync_wait(NULL, vk_sync, 0, VK_SYNC_WAIT_PENDING,
                                  os_time_get_nano() + 5000000000ull) != VK_SUCCESS)
            return false;
         simple_mtx_lock(&sync->mtx);
         signaled = sync->signaled;
         pending = sync->pending;
         fence = sync->fence;
         simple_mtx_unlock(&sync->mtx);
      }

      if (!signaled && pending && fence) {
         if (fence & PETRAGPU_FENCE_GFX_FLAG) {
            gfx_fence = fence;
         } else {
            /* Non-GFX0 fence (e.g. compute queue blit): wait before handing to compositor. */
            if (radv_petra_fence_wait(ws, fence, os_time_get_nano() + 5000000000ull) != VK_SUCCESS)
               return false;
         }
      }
   } else {
      simple_mtx_lock(&ws->submit_mtx);
      gfx_fence = ws->last_fence[0];
      simple_mtx_unlock(&ws->submit_mtx);
   }

   PetraGpuPresentAbi d;
   memset(&d, 0, sizeof(d));
   d.size = sizeof(d);
   d.width = width;
   d.height = height;
   d.pitch_bytes = row_pitch;
   d.format = format;
   d.flags = (vsync ? PETRAGPU_PRESENT_VSYNC : 0u) |
             (premul_alpha ? PETRAGPU_PRESENT_PREMUL_ALPHA : 0u);
   d.hwnd = (uint64_t)(uintptr_t)hwnd;
   d.vram_off = bo->vram_off;
   d.gfx_fence = gfx_fence;
   return ws->api->PresentWindow(ws->ctx_handle, &d) != 0;
}

bool
radv_petra_wsi_present(struct radeon_winsys *rws, struct radeon_winsys_bo *_bo, void *hwnd,
                       uint32_t width, uint32_t height, uint32_t row_pitch,
                       uint32_t format, bool vsync, bool premul_alpha)
{
   return radv_petra_wsi_present_fenced(rws, _bo, hwnd, width, height, row_pitch,
                                        format, vsync, premul_alpha, NULL);
}

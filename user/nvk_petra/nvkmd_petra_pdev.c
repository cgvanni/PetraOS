/* nvkmd_petra_pdev.c -- PetraOS physical device discovery and vk_sync backend for NVK. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>

#include "nvkmd_petra.h"
#include "util/cache_ops.h"
#include "util/os_time.h"
#include "vk_log.h"

#include <stdio.h>
#include <string.h>

static struct petra_nv_api s_api;
static simple_mtx_t s_api_mtx = SIMPLE_MTX_INITIALIZER;

const struct petra_nv_api *
nvkmd_petra_load_api(void)
{
   simple_mtx_lock(&s_api_mtx);
   if (s_api.loaded) {
      simple_mtx_unlock(&s_api_mtx);
      return &s_api;
   }

   HMODULE mod = LoadLibraryA("petranv.dll");
   if (!mod) {
      simple_mtx_unlock(&s_api_mtx);
      return NULL;
   }

#define LOAD_FN(field, sym)                                                    \
   do {                                                                        \
      *(void **)&s_api.field = (void *)GetProcAddress(mod, sym);               \
      if (!s_api.field) {                                                      \
         memset(&s_api, 0, sizeof(s_api));                                     \
         FreeLibrary(mod);                                                     \
         simple_mtx_unlock(&s_api_mtx);                                        \
         return NULL;                                                          \
      }                                                                        \
   } while (0)

   LOAD_FN(GetInfo,        "PetraNvGetInfo");
   LOAD_FN(QueryMem,       "PetraNvQueryMem");
   LOAD_FN(CreateContext,  "PetraNvCreateContext");
   LOAD_FN(DestroyContext, "PetraNvDestroyContext");
   LOAD_FN(AllocVram,      "PetraNvAllocVram");
   LOAD_FN(FreeVram,       "PetraNvFreeVram");
   LOAD_FN(MapVram,        "PetraNvMapVram");
   LOAD_FN(UnmapVram,      "PetraNvUnmapVram");
   LOAD_FN(VmMapVram,      "PetraNvVmMapVram");
   LOAD_FN(VmMapUser,      "PetraNvVmMapUser");
   LOAD_FN(VmUnmap,        "PetraNvVmUnmap");
   LOAD_FN(CreateChannel,  "PetraNvCreateChannel");
   LOAD_FN(DestroyChannel, "PetraNvDestroyChannel");
   LOAD_FN(SubmitPush,     "PetraNvSubmitPush");
   LOAD_FN(WaitFence,      "PetraNvWaitFence");
   LOAD_FN(MapFence,       "PetraNvMapFence");
   LOAD_FN(QueryFault,     "PetraNvQueryFault");
   LOAD_FN(PresentWindow,  "PetraNvPresentWindow");
#undef LOAD_FN

   s_api.loaded = true;
   simple_mtx_unlock(&s_api_mtx);
   return &s_api;
}

/* ------------------------------------------- Binary & Timeline vk_sync over channel fences */

uint64_t
nvkmd_petra_read_fence_u64(volatile const uint8_t *fence_page)
{
   if (!fence_page)
      return 0;
#ifdef _M_IX86
   volatile const uint32_t *p = (volatile const uint32_t *)(fence_page + PETRANV_FENCE_VALUE_OFF);
   uint32_t hi0, lo, hi1;
   do {
      hi0 = p[1];
      lo  = p[0];
      hi1 = p[1];
   } while (hi0 != hi1);
   return ((uint64_t)hi1 << 32) | (uint64_t)lo;
#else
   return *(volatile const uint64_t *)(fence_page + PETRANV_FENCE_VALUE_OFF);
#endif
}

static bool
petra_fence_is_complete(const struct petra_nv_api *api,
                        uint64_t ctx_h, uint64_t chan_h,
                        volatile const uint8_t *fence_page, uint64_t fence)
{
   if (!fence)
      return true;
   if (fence_page)
      return nvkmd_petra_read_fence_u64(fence_page) >= fence;
   return api && api->WaitFence(ctx_h, chan_h, fence, 0) != 0;
}

VkResult
nvkmd_petra_wait_fence_fast(const struct petra_nv_api *api,
                            uint64_t ctx_h, uint64_t chan_h,
                            volatile const uint8_t *fence_page,
                            uint64_t fence, uint64_t abs_timeout_ns)
{
   if (!fence)
      return VK_SUCCESS;
   if (petra_fence_is_complete(api, ctx_h, chan_h, fence_page, fence))
      return VK_SUCCESS;
   if (abs_timeout_ns == 0)
      return VK_TIMEOUT;

   /* Brief user-space spin on mapped fence page (~150 us) to catch fast submits
    * without entering kernel g_nv_mtx or sleeping a full 1 ms scheduler tick. */
   if (fence_page) {
      uint64_t spin_start = (uint64_t)os_time_get_nano();
      uint64_t spin_end = spin_start + 150000ull;
      if (abs_timeout_ns < spin_end)
         spin_end = abs_timeout_ns;
      for (;;) {
         for (int k = 0; k < 32; k++) {
            _mm_pause();
            if (nvkmd_petra_read_fence_u64(fence_page) >= fence)
               return VK_SUCCESS;
         }
         if ((uint64_t)os_time_get_nano() >= spin_end)
            break;
      }
      if ((uint64_t)os_time_get_nano() >= abs_timeout_ns) {
         return (nvkmd_petra_read_fence_u64(fence_page) >= fence)
            ? VK_SUCCESS : VK_TIMEOUT;
      }
   }

   if (!api)
      return VK_ERROR_DEVICE_LOST;

   uint64_t last_progress = fence_page ? nvkmd_petra_read_fence_u64(fence_page) : 0ull;
   uint64_t stall_ms = 0;

   for (;;) {
      uint64_t now = (uint64_t)os_time_get_nano();
      if (now >= abs_timeout_ns) {
         return petra_fence_is_complete(api, ctx_h, chan_h, fence_page, fence)
            ? VK_SUCCESS : VK_TIMEOUT;
      }

      uint64_t diff_ns = abs_timeout_ns - now;
      uint64_t total_rem_ms = (diff_ns > UINT64_MAX - 999999ull)
         ? (diff_ns / 1000000ull)
         : ((diff_ns + 999999ull) / 1000000ull);
      bool escalated = false;
      uint64_t rem_ms;
      if (abs_timeout_ns == UINT64_MAX && stall_ms >= 10000ull) {
         rem_ms = 15000ull;
         escalated = true;
      } else {
         rem_ms = (total_rem_ms > 5000ull) ? 5000ull : total_rem_ms;
         if (rem_ms == 0)
            rem_ms = 1;
      }

      uint64_t t0 = (uint64_t)os_time_get_nano();
      if (api->WaitFence(ctx_h, chan_h, fence, rem_ms))
         return VK_SUCCESS;
      uint64_t elapsed_ms = ((uint64_t)os_time_get_nano() - t0) / 1000000ull;

      if (escalated) {
         if (petra_fence_is_complete(api, ctx_h, chan_h, fence_page, fence))
            return VK_SUCCESS;
         fprintf(stderr, "nvkmd_petra: WaitFence ESCALATED TIMEOUT (chan=%llu fence=%llu)\n",
                 (unsigned long long)chan_h, (unsigned long long)fence);
         return VK_ERROR_DEVICE_LOST;
      }

      /* If kernel rejected immediately on a >= 100 ms wait, channel is failed/destroyed. */
      if (rem_ms >= 100ull && elapsed_ms * 2ull < rem_ms) {
         if (petra_fence_is_complete(api, ctx_h, chan_h, fence_page, fence))
            return VK_SUCCESS;
         fprintf(stderr, "nvkmd_petra: WaitFence immediate reject (chan=%llu fence=%llu rem=%llu elapsed=%llu)\n",
                 (unsigned long long)chan_h, (unsigned long long)fence,
                 (unsigned long long)rem_ms, (unsigned long long)elapsed_ms);
         return VK_ERROR_DEVICE_LOST;
      }

      uint64_t cur_progress = fence_page ? nvkmd_petra_read_fence_u64(fence_page) : 0ull;
      if (cur_progress > last_progress) {
         last_progress = cur_progress;
         stall_ms = 0;
      } else {
         stall_ms += elapsed_ms ? elapsed_ms : rem_ms;
      }

      if ((uint64_t)os_time_get_nano() >= abs_timeout_ns)
         return VK_TIMEOUT;
   }
}

void
nvkmd_petra_sync_poll_locked(struct nvkmd_petra_sync *ps)
{
   for (int i = 0; i < NVKMD_PETRA_SYNC_MAX_PENDING; i++) {
      if (!ps->pending[i].active)
         continue;
      if (petra_fence_is_complete(ps->api, ps->pending[i].ctx_h, ps->pending[i].chan_h,
                                  ps->pending[i].fence_page, ps->pending[i].fence)) {
         if (ps->pending[i].value > ps->value)
            ps->value = ps->pending[i].value;
         ps->pending[i].active = false;
      }
   }
}

static VkResult
petra_sync_init(struct vk_device *device, struct vk_sync *sync, uint64_t initial_value)
{
   (void)device;
   struct nvkmd_petra_sync *ps = container_of(sync, struct nvkmd_petra_sync, base);
   simple_mtx_init(&ps->mtx, mtx_plain);
   ps->is_timeline = (sync->flags & VK_SYNC_IS_TIMELINE) != 0;
   ps->value       = ps->is_timeline ? initial_value : (initial_value ? 1ull : 0ull);
   memset(ps->pending, 0, sizeof(ps->pending));
   ps->api         = nvkmd_petra_load_api();
   return VK_SUCCESS;
}

bool
nvkmd_petra_is_petra_sync(const struct vk_sync *sync)
{
   return sync && sync->type && sync->type->init == petra_sync_init;
}

static void
petra_sync_finish(struct vk_device *device, struct vk_sync *sync)
{
   (void)device;
   struct nvkmd_petra_sync *ps = container_of(sync, struct nvkmd_petra_sync, base);
   simple_mtx_destroy(&ps->mtx);
}

static VkResult
petra_sync_signal(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   (void)device;
   struct nvkmd_petra_sync *ps = container_of(sync, struct nvkmd_petra_sync, base);
   simple_mtx_lock(&ps->mtx);
   if (ps->is_timeline) {
      if (value > ps->value)
         ps->value = value;
      for (int i = 0; i < NVKMD_PETRA_SYNC_MAX_PENDING; i++) {
         if (ps->pending[i].active && ps->pending[i].value <= ps->value)
            ps->pending[i].active = false;
      }
   } else {
      ps->value = 1ull;
      memset(ps->pending, 0, sizeof(ps->pending));
   }
   simple_mtx_unlock(&ps->mtx);
   return VK_SUCCESS;
}

static VkResult
petra_sync_get_value(struct vk_device *device, struct vk_sync *sync, uint64_t *value)
{
   (void)device;
   struct nvkmd_petra_sync *ps = container_of(sync, struct nvkmd_petra_sync, base);
   simple_mtx_lock(&ps->mtx);
   nvkmd_petra_sync_poll_locked(ps);
   *value = ps->value;
   simple_mtx_unlock(&ps->mtx);
   return VK_SUCCESS;
}

static VkResult
petra_sync_reset(struct vk_device *device, struct vk_sync *sync)
{
   (void)device;
   struct nvkmd_petra_sync *ps = container_of(sync, struct nvkmd_petra_sync, base);
   simple_mtx_lock(&ps->mtx);
   ps->value = 0ull;
   memset(ps->pending, 0, sizeof(ps->pending));
   simple_mtx_unlock(&ps->mtx);
   return VK_SUCCESS;
}

static VkResult
petra_sync_move(struct vk_device *device, struct vk_sync *dst, struct vk_sync *src)
{
   (void)device;
   struct nvkmd_petra_sync *d = container_of(dst, struct nvkmd_petra_sync, base);
   struct nvkmd_petra_sync *s = container_of(src, struct nvkmd_petra_sync, base);
   if (d == s) return VK_SUCCESS;

   simple_mtx_lock(&s->mtx);
   uint64_t val = s->value;
   const struct petra_nv_api *api = s->api;
   struct nvkmd_petra_sync_point pts[NVKMD_PETRA_SYNC_MAX_PENDING];
   memcpy(pts, s->pending, sizeof(pts));
   s->value = 0ull;
   memset(s->pending, 0, sizeof(s->pending));
   simple_mtx_unlock(&s->mtx);

   simple_mtx_lock(&d->mtx);
   d->value = val;
   if (api) d->api = api;
   memcpy(d->pending, pts, sizeof(pts));
   simple_mtx_unlock(&d->mtx);
   return VK_SUCCESS;
}

static VkResult
petra_sync_wait(struct vk_device *device, struct vk_sync *sync, uint64_t wait_value,
                enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   if (!nvkmd_petra_is_petra_sync(sync)) {
      if (sync && sync->type && sync->type->wait)
         return sync->type->wait(device, sync, wait_value, wait_flags, abs_timeout_ns);
      return VK_SUCCESS;
   }
   (void)device;
   struct nvkmd_petra_sync *ps = container_of(sync, struct nvkmd_petra_sync, base);
   const uint64_t target = ps->is_timeline ? wait_value : 1ull;
   if (target == 0ull)
      return VK_SUCCESS;

   unsigned spins = 0;
   for (;;) {
      simple_mtx_lock(&ps->mtx);
      nvkmd_petra_sync_poll_locked(ps);
      if (ps->value >= target) {
         simple_mtx_unlock(&ps->mtx);
         return VK_SUCCESS;
      }

      /* Find the earliest pending point with value >= target. */
      int best = -1;
      for (int i = 0; i < NVKMD_PETRA_SYNC_MAX_PENDING; i++) {
         if (!ps->pending[i].active || ps->pending[i].value < target)
            continue;
         if (best < 0 || ps->pending[i].value < ps->pending[best].value)
            best = i;
      }

      if (wait_flags & VK_SYNC_WAIT_PENDING) {
         if (best >= 0) {
            simple_mtx_unlock(&ps->mtx);
            return VK_SUCCESS;
         }
         simple_mtx_unlock(&ps->mtx);
         if (abs_timeout_ns == 0 || (uint64_t)os_time_get_nano() >= abs_timeout_ns)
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
         continue;
      }

      struct nvkmd_petra_sync_point pt;
      memset(&pt, 0, sizeof(pt));
      if (best >= 0)
         pt = ps->pending[best];
      const struct petra_nv_api *api = ps->api;
      simple_mtx_unlock(&ps->mtx);

      if (!pt.active || !api || !pt.ctx_h || !pt.chan_h || !pt.fence) {
         if (abs_timeout_ns == 0 || (uint64_t)os_time_get_nano() >= abs_timeout_ns)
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
         continue;
      }

      VkResult wres = nvkmd_petra_wait_fence_fast(api, pt.ctx_h, pt.chan_h,
                                                  pt.fence_page, pt.fence, abs_timeout_ns);
      if (wres == VK_SUCCESS) {
         simple_mtx_lock(&ps->mtx);
         if (pt.value > ps->value)
            ps->value = pt.value;
         for (int i = 0; i < NVKMD_PETRA_SYNC_MAX_PENDING; i++) {
            if (ps->pending[i].active &&
                ps->pending[i].ctx_h == pt.ctx_h &&
                ps->pending[i].chan_h == pt.chan_h &&
                ps->pending[i].fence <= pt.fence) {
               if (ps->pending[i].value > ps->value)
                  ps->value = ps->pending[i].value;
               ps->pending[i].active = false;
            }
         }
         simple_mtx_unlock(&ps->mtx);
         return VK_SUCCESS;
      }
      return wres;
   }
}

static VkResult
petra_sync_wait_many(struct vk_device *device, uint32_t wait_count,
                     const struct vk_sync_wait *waits,
                     enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   if (wait_count == 0) return VK_SUCCESS;
   if (wait_count == 1)
      return petra_sync_wait(device, waits[0].sync, waits[0].wait_value,
                             wait_flags, abs_timeout_ns);
   bool any = (wait_flags & VK_SYNC_WAIT_ANY) != 0;
   if (!any) {
      for (uint32_t i = 0; i < wait_count; i++) {
         VkResult res = petra_sync_wait(device, waits[i].sync, waits[i].wait_value,
                                        wait_flags, abs_timeout_ns);
         if (res != VK_SUCCESS)
            return res;
      }
      return VK_SUCCESS;
   }

   unsigned spins = 0;
   for (;;) {
      for (uint32_t i = 0; i < wait_count; i++) {
         VkResult res = petra_sync_wait(device, waits[i].sync, waits[i].wait_value,
                                        wait_flags, 0);
         if (res == VK_SUCCESS)
            return VK_SUCCESS;
         if (res != VK_TIMEOUT)
            return res;
      }
      if (abs_timeout_ns == 0 || (uint64_t)os_time_get_nano() >= abs_timeout_ns)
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

void
nvkmd_petra_init_sync_types(struct vk_sync_type *binary_type,
                            struct vk_sync_type *timeline_type)
{
   /* Expose separate binary and timeline sync types so supported_sync_types[1]
    * is non-NULL. Mesa's vk_sync.c can_wait_many() skips per-element type
    * checks when only one sync type is listed, which breaks mixed waits that
    * include WSI's vk_sync_dummy_type (8-byte struct). */
   memset(binary_type, 0, sizeof(*binary_type));
   binary_type->size = sizeof(struct nvkmd_petra_sync);
   /* Note: VK_SYNC_FEATURE_WAIT_BEFORE_SIGNAL is intentionally omitted so Mesa's
    * common queue runtime handles wait-before-signal via its submit thread instead
    * of blocking inside nvkmd_petra_ctx_wait(). */
   binary_type->features = VK_SYNC_FEATURE_BINARY |
                           VK_SYNC_FEATURE_GPU_WAIT | VK_SYNC_FEATURE_GPU_MULTI_WAIT |
                           VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_RESET |
                           VK_SYNC_FEATURE_CPU_SIGNAL | VK_SYNC_FEATURE_WAIT_ANY |
                           VK_SYNC_FEATURE_WAIT_PENDING;
   binary_type->init      = petra_sync_init;
   binary_type->finish    = petra_sync_finish;
   binary_type->signal    = petra_sync_signal;
   binary_type->reset     = petra_sync_reset;
   binary_type->move      = petra_sync_move;
   binary_type->wait      = petra_sync_wait;
   binary_type->wait_many = petra_sync_wait_many;

   memset(timeline_type, 0, sizeof(*timeline_type));
   timeline_type->size = sizeof(struct nvkmd_petra_sync);
   timeline_type->features = VK_SYNC_FEATURE_TIMELINE |
                             VK_SYNC_FEATURE_GPU_WAIT |
                             VK_SYNC_FEATURE_CPU_WAIT |
                             VK_SYNC_FEATURE_CPU_SIGNAL | VK_SYNC_FEATURE_WAIT_ANY |
                             VK_SYNC_FEATURE_WAIT_PENDING;
   timeline_type->init      = petra_sync_init;
   timeline_type->finish    = petra_sync_finish;
   timeline_type->signal    = petra_sync_signal;
   timeline_type->get_value = petra_sync_get_value;
   timeline_type->wait      = petra_sync_wait;
   timeline_type->wait_many = petra_sync_wait_many;
}

/* ------------------------------------------- Physical Device */

static void
nvkmd_petra_pdev_destroy(struct nvkmd_pdev *_pdev)
{
   struct nvkmd_petra_pdev *pdev = nvkmd_petra_pdev(_pdev);
   FREE(pdev);
}

static uint64_t
nvkmd_petra_pdev_get_vram_used(struct nvkmd_pdev *_pdev)
{
   struct nvkmd_petra_pdev *pdev = nvkmd_petra_pdev(_pdev);
   PetraNvMemInfoAbi mem;
   memset(&mem, 0, sizeof(mem));
   mem.size = sizeof(mem);
   if (!pdev->api->QueryMem(&mem))
      return 0;
   return (mem.vram_total > mem.vram_free) ? (mem.vram_total - mem.vram_free) : 0;
}

const struct nvkmd_pdev_ops nvkmd_petra_pdev_ops = {
   .destroy            = nvkmd_petra_pdev_destroy,
   .get_vram_used      = nvkmd_petra_pdev_get_vram_used,
   .get_drm_primary_fd = NULL,
   .create_dev         = nvkmd_petra_create_dev,
};

VkResult
nvkmd_petra_try_create_pdev(struct vk_object_base *log_obj,
                            enum nvk_debug debug_flags,
                            struct nvkmd_pdev **pdev_out)
{
   const struct petra_nv_api *api = nvkmd_petra_load_api();
   if (!api)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   PetraNvInfoAbi hw;
   memset(&hw, 0, sizeof(hw));
   hw.size = sizeof(hw);
   if (!api->GetInfo(&hw) || !hw.present)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   struct nvkmd_petra_pdev *pdev = CALLOC_STRUCT(nvkmd_petra_pdev);
   if (!pdev)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   pdev->base.ops         = &nvkmd_petra_pdev_ops;
   pdev->base.debug_flags = debug_flags;
   pdev->api              = api;
   pdev->hw               = hw;

   struct nv_device_info *di = &pdev->base.dev_info;
   di->type              = NV_DEVICE_TYPE_DIS;
   di->device_id         = hw.device_id;
   di->chipset           = (uint16_t)hw.chipset;
   snprintf(di->device_name, sizeof(di->device_name), "%s", hw.name);
   if ((hw.chipset & 0xFF0u) == 0x170u)
      snprintf(di->chipset_name, sizeof(di->chipset_name), "GA10%X", hw.chipset & 0xFu);
   else
      snprintf(di->chipset_name, sizeof(di->chipset_name), "NV%03X", hw.chipset & 0xFFFu);
   di->pci.domain        = 0;
   di->pci.bus           = (uint8_t)hw.pci_bus;
   di->pci.dev           = (uint8_t)hw.pci_dev;
   di->pci.func          = (uint8_t)hw.pci_func;
   di->pci.revision_id   = (uint8_t)hw.pci_rev;

   /* Ampere GA102 (SM 8.6) compute & graphics parameters */
   di->sm                = 86;
   di->gpc_count         = (uint8_t)(hw.gpc_count ? hw.gpc_count : 7u);
   di->tpc_count         = (uint16_t)(hw.tpc_count ? hw.tpc_count : 40u);
   di->mp_per_tpc        = 2;
   di->max_warps_per_mp  = (uint8_t)(hw.max_warps_per_sm ? hw.max_warps_per_sm : 48u);
   di->max_blocks_per_mp = 16;
   di->has_transfer_queue = true;
   di->has_video         = false;
   di->nc_atom_size_B    = (uint16_t)util_cache_granularity();

   di->cls_copy          = (uint16_t)hw.cls_copy;
   di->cls_eng2d         = (uint16_t)hw.cls_eng2d;
   di->cls_eng3d         = (uint16_t)hw.cls_eng3d;
   di->cls_m2mf          = (uint16_t)hw.cls_m2mf;
   di->cls_compute       = (uint16_t)hw.cls_compute;
   di->cls_gpfifo        = (uint16_t)hw.cls_gpfifo;
   di->cls_vdec          = 0;

   di->vram_size_B       = hw.vram_size;
   di->bar_size_B        = hw.vram_vis_size;
   di->max_smem_per_wg_kB = 99;
   di->sm_smem_sizes_kB[0] = 8;
   di->sm_smem_sizes_kB[1] = 16;
   di->sm_smem_sizes_kB[2] = 32;
   di->sm_smem_sizes_kB[3] = 64;
   di->sm_smem_sizes_kB[4] = 100;
   di->sm_smem_size_count  = 5;

   pdev->base.kmd_info = (struct nvkmd_info) {
      .has_dma_buf       = false,
      .has_get_vram_used = true,
      .has_alloc_tiled   = true,
      .has_map_fixed     = false,
      .has_overmap       = false,
      .has_compression   = false,
   };
   pdev->base.bind_align_B = 4096u;

   nvkmd_petra_init_sync_types(&pdev->sync_type, &pdev->timeline_sync_type);
   /* Timeline type must be sync_types[0] because nvk_mem_stream.c indexes [0]. */
   pdev->sync_types[0]   = &pdev->timeline_sync_type;
   pdev->sync_types[1]   = &pdev->sync_type;
   pdev->sync_types[2]   = NULL;
   pdev->base.sync_types = pdev->sync_types;

   *pdev_out = &pdev->base;
   return VK_SUCCESS;
}

/* nvkmd_petra_dev.c -- PetraOS logical device & GPU VA heap manager for NVK. */
#include "nvkmd_petra.h"
#include "util/os_time.h"
#include "vk_log.h"

/* MSVC's <stdarg.h> defines va_start/va_end as macros; undefine them before
 * accessing struct nvkmd_dev::va_start / va_end fields. */
#undef va_start
#undef va_end

static void
nvkmd_petra_dev_destroy(struct nvkmd_dev *_dev)
{
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_dev);

   simple_mtx_lock(&dev->heap_mtx);
   util_vma_heap_finish(&dev->replay_heap);
   util_vma_heap_finish(&dev->heap);
   simple_mtx_unlock(&dev->heap_mtx);
   simple_mtx_destroy(&dev->heap_mtx);

   if (dev->ctx_h)
      dev->api->DestroyContext(dev->ctx_h);

   simple_mtx_destroy(&dev->base.mems_mutex);
   FREE(dev);
}

static uint64_t
nvkmd_petra_dev_get_gpu_timestamp(struct nvkmd_dev *_dev)
{
   (void)_dev;
   return (uint64_t)os_time_get_nano();
}

const struct nvkmd_dev_ops nvkmd_petra_dev_ops = {
   .destroy           = nvkmd_petra_dev_destroy,
   .get_gpu_timestamp = nvkmd_petra_dev_get_gpu_timestamp,
   .get_drm_fd        = NULL,
   .alloc_mem         = nvkmd_petra_alloc_mem,
   .alloc_tiled_mem   = nvkmd_petra_alloc_tiled_mem,
   .import_dma_buf    = NULL,
   .alloc_va          = nvkmd_petra_alloc_va,
   .create_ctx        = nvkmd_petra_create_ctx,
};

VkResult
nvkmd_petra_create_dev(struct nvkmd_pdev *_pdev,
                       struct vk_object_base *log_obj,
                       struct nvkmd_dev **dev_out)
{
   struct nvkmd_petra_pdev *pdev = nvkmd_petra_pdev(_pdev);

   struct nvkmd_petra_dev *dev = CALLOC_STRUCT(nvkmd_petra_dev);
   if (!dev)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   uint64_t ctx_h = 0;
   if (!pdev->api->CreateContext(0, &ctx_h) || !ctx_h) {
      FREE(dev);
      return vk_error(log_obj, VK_ERROR_INITIALIZATION_FAILED);
   }

   dev->base.ops      = &nvkmd_petra_dev_ops;
   dev->base.pdev     = _pdev;
   dev->base.va_start = NVKMD_PETRA_HEAP_START;
   dev->base.va_end   = NVKMD_PETRA_REPLAY_HEAP_END;
   list_inithead(&dev->base.mems);
   simple_mtx_init(&dev->base.mems_mutex, mtx_plain);

   dev->api             = pdev->api;
   dev->ctx_h           = ctx_h;
   dev->next_log_handle = 1u;

   simple_mtx_init(&dev->heap_mtx, mtx_plain);
   util_vma_heap_init(&dev->heap, NVKMD_PETRA_HEAP_START,
                      NVKMD_PETRA_HEAP_END - NVKMD_PETRA_HEAP_START);
   util_vma_heap_init(&dev->replay_heap, NVKMD_PETRA_REPLAY_HEAP_START,
                      NVKMD_PETRA_REPLAY_HEAP_END - NVKMD_PETRA_REPLAY_HEAP_START);

   *dev_out = &dev->base;
   return VK_SUCCESS;
}

bool
nvkmd_petra_wsi_can_present(struct nvkmd_dev *_dev, void *hwnd)
{
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_dev);
   if (!dev || !dev->api || !dev->api->PresentWindow || !dev->ctx_h || !hwnd)
      return false;

   PetraNvPresentAbi q;
   memset(&q, 0, sizeof(q));
   q.size  = sizeof(q);
   q.hwnd  = (uint64_t)(uintptr_t)hwnd;
   q.flags = PETRANV_PRESENT_QUERY;
   return dev->api->PresentWindow(dev->ctx_h, &q) != 0;
}

bool
nvkmd_petra_wsi_mem_is_presentable(struct nvkmd_dev *_dev, struct nvkmd_mem *_mem)
{
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_dev);
   struct nvkmd_petra_mem *mem = nvkmd_petra_mem(_mem);
   return dev && mem && mem->is_vram && mem->is_vram_vis;
}

bool
nvkmd_petra_wsi_present(struct nvkmd_dev *_dev, struct nvkmd_mem *_mem,
                        void *hwnd, uint32_t width, uint32_t height,
                        uint32_t row_pitch, uint32_t format, bool vsync,
                        bool premul_alpha)
{
   (void)premul_alpha;
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_dev);
   struct nvkmd_petra_mem *mem = nvkmd_petra_mem(_mem);
   if (!dev || !mem || !mem->is_vram || !mem->is_vram_vis ||
       !dev->api || !dev->api->PresentWindow || !dev->ctx_h || !hwnd)
      return false;

   PetraNvPresentAbi d;
   memset(&d, 0, sizeof(d));
   d.size        = sizeof(d);
   d.hwnd        = (uint64_t)(uintptr_t)hwnd;
   d.vram_off    = mem->vram_off;
   d.width       = width;
   d.height      = height;
   d.pitch_bytes = row_pitch;
   d.format      = format;
   d.flags       = vsync ? PETRANV_PRESENT_VSYNC : 0u;
   return dev->api->PresentWindow(dev->ctx_h, &d) != 0;
}

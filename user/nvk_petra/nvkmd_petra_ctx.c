/* nvkmd_petra_ctx.c -- PetraOS GPFIFO execution and VM-bind context for NVK. */
#include "nvkmd_petra.h"
#include "vk_log.h"

static VkResult
nvkmd_petra_ctx_flush(struct nvkmd_ctx *_ctx, struct vk_object_base *log_obj)
{
   struct nvkmd_petra_ctx *ctx = nvkmd_petra_ctx(_ctx);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_ctx->dev);

   if (ctx->is_bind)
      return VK_SUCCESS;

   simple_mtx_lock(&ctx->submit_mtx);
   uint32_t count = util_dynarray_num_elements(&ctx->pending_pushes, PetraNvPushAbi);
   if (count == 0) {
      simple_mtx_unlock(&ctx->submit_mtx);
      return VK_SUCCESS;
   }

   const PetraNvPushAbi *arr = util_dynarray_begin(&ctx->pending_pushes);
   uint32_t off = 0;
   while (off < count) {
      uint32_t batch = count - off;
      if (batch > PETRANV_MAX_PUSHES)
         batch = PETRANV_MAX_PUSHES;
      uint64_t fence = 0;
      if (!dev->api->SubmitPush(dev->ctx_h, ctx->chan_h, arr + off, batch, &fence)) {
         fprintf(stderr, "nvkmd_petra: SubmitPush FAILED (chan=%llu batch=%u va0=0x%llx dw0=%u)\n",
                 (unsigned long long)ctx->chan_h, batch,
                 (unsigned long long)arr[off].gpu_va, arr[off].dw_count);
         util_dynarray_clear(&ctx->pending_pushes);
         simple_mtx_unlock(&ctx->submit_mtx);
         return vk_error(log_obj, VK_ERROR_DEVICE_LOST);
      }
      ctx->last_fence = fence;
      off += batch;
   }
   util_dynarray_clear(&ctx->pending_pushes);
   simple_mtx_unlock(&ctx->submit_mtx);
   return VK_SUCCESS;
}

static VkResult
nvkmd_petra_ctx_sync(struct nvkmd_ctx *_ctx, struct vk_object_base *log_obj)
{
   struct nvkmd_petra_ctx *ctx = nvkmd_petra_ctx(_ctx);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_ctx->dev);

   VkResult res = nvkmd_petra_ctx_flush(_ctx, log_obj);
   if (res != VK_SUCCESS || ctx->is_bind || !ctx->last_fence)
      return res;

   res = nvkmd_petra_wait_fence_fast(dev->api, dev->ctx_h, ctx->chan_h,
                                     ctx->fence_page, ctx->last_fence, UINT64_MAX);
   if (res != VK_SUCCESS) {
      fprintf(stderr, "nvkmd_petra: ctx_sync WaitFence FAILED (chan=%llu fence=%llu res=%d)\n",
              (unsigned long long)ctx->chan_h, (unsigned long long)ctx->last_fence, (int)res);
      return vk_error(log_obj, VK_ERROR_DEVICE_LOST);
   }
   return VK_SUCCESS;
}

static void
nvkmd_petra_ctx_destroy(struct nvkmd_ctx *_ctx)
{
   struct nvkmd_petra_ctx *ctx = nvkmd_petra_ctx(_ctx);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_ctx->dev);

   util_dynarray_fini(&ctx->pending_pushes);
   if (!ctx->is_bind && ctx->chan_h)
      dev->api->DestroyChannel(dev->ctx_h, ctx->chan_h);
   simple_mtx_destroy(&ctx->submit_mtx);
   FREE(ctx);
}

static VkResult
nvkmd_petra_ctx_wait(struct nvkmd_ctx *_ctx,
                     struct vk_object_base *log_obj,
                     uint32_t wait_count,
                     const struct vk_sync_wait *waits)
{
   struct nvkmd_petra_ctx *ctx = nvkmd_petra_ctx(_ctx);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_ctx->dev);

   for (uint32_t i = 0; i < wait_count; i++) {
      if (!waits[i].sync || !nvkmd_petra_is_petra_sync(waits[i].sync))
         continue;
      struct nvkmd_petra_sync *ps = container_of(waits[i].sync, struct nvkmd_petra_sync, base);
      uint64_t target = ps->is_timeline ? waits[i].wait_value : 1ull;
      if (target == 0ull)
         continue;

      simple_mtx_lock(&ps->mtx);
      nvkmd_petra_sync_poll_locked(ps);
      if (ps->value >= target) {
         simple_mtx_unlock(&ps->mtx);
         continue;
      }
      int best = -1;
      for (int p = 0; p < NVKMD_PETRA_SYNC_MAX_PENDING; p++) {
         if (!ps->pending[p].active || ps->pending[p].value < target)
            continue;
         if (best < 0 || ps->pending[p].value < ps->pending[best].value)
            best = p;
      }
      struct nvkmd_petra_sync_point pt;
      memset(&pt, 0, sizeof(pt));
      if (best >= 0)
         pt = ps->pending[best];
      const struct petra_nv_api *api = ps->api;
      simple_mtx_unlock(&ps->mtx);

      if (pt.active && api && pt.ctx_h && pt.chan_h && pt.fence) {
         /* Submissions on the same GPFIFO channel execute strictly FIFO; skip CPU stall. */
         if (!ctx->is_bind && pt.ctx_h == dev->ctx_h && pt.chan_h == ctx->chan_h)
            continue;

         VkResult wres = nvkmd_petra_wait_fence_fast(api, pt.ctx_h, pt.chan_h,
                                                     pt.fence_page, pt.fence, UINT64_MAX);
         if (wres != VK_SUCCESS) {
            fprintf(stderr, "nvkmd_petra: ctx_wait WaitFence FAILED (chan=%llu fence=%llu target=%llu res=%d)\n",
                    (unsigned long long)pt.chan_h, (unsigned long long)pt.fence,
                    (unsigned long long)target, (int)wres);
            return vk_error(log_obj, VK_ERROR_DEVICE_LOST);
         }
         simple_mtx_lock(&ps->mtx);
         if (pt.value > ps->value)
            ps->value = pt.value;
         for (int p = 0; p < NVKMD_PETRA_SYNC_MAX_PENDING; p++) {
            if (ps->pending[p].active &&
                ps->pending[p].ctx_h == pt.ctx_h &&
                ps->pending[p].chan_h == pt.chan_h &&
                ps->pending[p].fence <= pt.fence) {
               if (ps->pending[p].value > ps->value)
                  ps->value = ps->pending[p].value;
               ps->pending[p].active = false;
            }
         }
         simple_mtx_unlock(&ps->mtx);
      } else {
         /* Not yet signaled/pending: block until the producer signals this sync object. */
         VkResult wres = waits[i].sync->type->wait(NULL, waits[i].sync,
                                                   waits[i].wait_value,
                                                   VK_SYNC_WAIT_COMPLETE, UINT64_MAX);
         if (wres != VK_SUCCESS)
            return vk_error(log_obj, VK_ERROR_DEVICE_LOST);
      }
   }
   return VK_SUCCESS;
}

static VkResult
nvkmd_petra_ctx_exec(struct nvkmd_ctx *_ctx,
                     struct vk_object_base *log_obj,
                     uint32_t exec_count,
                     const struct nvkmd_ctx_exec *execs)
{
   struct nvkmd_petra_ctx *ctx = nvkmd_petra_ctx(_ctx);
   if (ctx->is_bind)
      return vk_error(log_obj, VK_ERROR_UNKNOWN);

   simple_mtx_lock(&ctx->submit_mtx);
   size_t orig_size = ctx->pending_pushes.size;
   for (uint32_t i = 0; i < exec_count; i++) {
      if (execs[i].size_B == 0)
         continue;
      PetraNvPushAbi *slot = util_dynarray_grow(&ctx->pending_pushes, PetraNvPushAbi, 1);
      if (!slot) {
         ctx->pending_pushes.size = orig_size;
         simple_mtx_unlock(&ctx->submit_mtx);
         return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      slot->gpu_va   = execs[i].addr;
      slot->dw_count = execs[i].size_B / 4u;
      slot->flags    = execs[i].no_prefetch ? PETRANV_PUSH_NO_PREFETCH : 0u;
   }
   simple_mtx_unlock(&ctx->submit_mtx);
   return VK_SUCCESS;
}

static VkResult
nvkmd_petra_ctx_bind(struct nvkmd_ctx *_ctx,
                     struct vk_object_base *log_obj,
                     uint32_t bind_count,
                     const struct nvkmd_ctx_bind *binds)
{
   (void)_ctx;
   for (uint32_t i = 0; i < bind_count; i++) {
      VkResult res;
      if (binds[i].op == NVKMD_BIND_OP_BIND) {
         res = nvkmd_va_bind_mem(binds[i].va, log_obj, binds[i].va_offset_B,
                                 binds[i].mem, binds[i].mem_offset_B,
                                 binds[i].range_B);
      } else {
         res = nvkmd_va_unbind(binds[i].va, log_obj, binds[i].va_offset_B,
                               binds[i].range_B);
      }
      if (res != VK_SUCCESS)
         return res;
   }
   return VK_SUCCESS;
}

static VkResult
nvkmd_petra_ctx_signal(struct nvkmd_ctx *_ctx,
                       struct vk_object_base *log_obj,
                       uint32_t signal_count,
                       const struct vk_sync_signal *signals)
{
   struct nvkmd_petra_ctx *ctx = nvkmd_petra_ctx(_ctx);
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_ctx->dev);

   VkResult res = nvkmd_petra_ctx_flush(_ctx, log_obj);
   if (res != VK_SUCCESS)
      return res;

   /* Read last_fence under submit_mtx so 32-bit x86 builds never tear the 64-bit load. */
   simple_mtx_lock(&ctx->submit_mtx);
   uint64_t last_fence = ctx->last_fence;
   simple_mtx_unlock(&ctx->submit_mtx);

   for (uint32_t i = 0; i < signal_count; i++) {
      if (!signals[i].sync || !nvkmd_petra_is_petra_sync(signals[i].sync))
         continue;
      struct nvkmd_petra_sync *ps = container_of(signals[i].sync, struct nvkmd_petra_sync, base);
      uint64_t sig_val = ps->is_timeline ? signals[i].signal_value : 1ull;

      simple_mtx_lock(&ps->mtx);
      if (ctx->is_bind || !last_fence) {
         if (sig_val > ps->value)
            ps->value = sig_val;
         if (!ps->is_timeline)
            memset(ps->pending, 0, sizeof(ps->pending));
      } else {
         int slot = -1;
         if (!ps->is_timeline) {
            memset(ps->pending, 0, sizeof(ps->pending));
            ps->value = 0ull;
            slot = 0;
         } else {
            for (;;) {
               /* Retire already-completed points in userspace before searching for a slot. */
               nvkmd_petra_sync_poll_locked(ps);
               slot = -1;
               for (int p = 0; p < NVKMD_PETRA_SYNC_MAX_PENDING; p++) {
                  if (!ps->pending[p].active) {
                     if (slot < 0) slot = p;
                  } else if (ps->pending[p].ctx_h == dev->ctx_h &&
                             ps->pending[p].chan_h == ctx->chan_h &&
                             ps->pending[p].fence == last_fence) {
                     if (ps->pending[p].value > sig_val)
                        sig_val = ps->pending[p].value;
                     slot = p;
                     break;
                  }
               }
               if (slot >= 0)
                  break;

               /* Evict the oldest pending entry after waiting for it to finish. */
               int oldest = 0;
               for (int p = 1; p < NVKMD_PETRA_SYNC_MAX_PENDING; p++) {
                  if (ps->pending[p].value < ps->pending[oldest].value)
                     oldest = p;
               }
               struct nvkmd_petra_sync_point ev = ps->pending[oldest];
               const struct petra_nv_api *api = ps->api;
               simple_mtx_unlock(&ps->mtx);
               VkResult wres = VK_SUCCESS;
               if (api && ev.ctx_h && ev.chan_h && ev.fence)
                  wres = nvkmd_petra_wait_fence_fast(api, ev.ctx_h, ev.chan_h,
                                                     ev.fence_page, ev.fence, UINT64_MAX);
               if (wres != VK_SUCCESS)
                  return vk_error(log_obj, VK_ERROR_DEVICE_LOST);
               simple_mtx_lock(&ps->mtx);
               if (ev.value > ps->value)
                  ps->value = ev.value;
               /* Only clear the evicted slot if another thread did not already reuse it. */
               if (ps->pending[oldest].active &&
                   ps->pending[oldest].ctx_h  == ev.ctx_h &&
                   ps->pending[oldest].chan_h == ev.chan_h &&
                   ps->pending[oldest].fence  == ev.fence &&
                   ps->pending[oldest].value  == ev.value) {
                  ps->pending[oldest].active = false;
               }
            }
         }
         ps->pending[slot].active     = true;
         ps->pending[slot].value      = sig_val;
         ps->pending[slot].ctx_h      = dev->ctx_h;
         ps->pending[slot].chan_h     = ctx->chan_h;
         ps->pending[slot].fence      = last_fence;
         ps->pending[slot].fence_page = ctx->fence_page;
         ps->api                      = dev->api;
      }
      simple_mtx_unlock(&ps->mtx);
   }
   return VK_SUCCESS;
}

const struct nvkmd_ctx_ops nvkmd_petra_ctx_ops = {
   .destroy = nvkmd_petra_ctx_destroy,
   .wait    = nvkmd_petra_ctx_wait,
   .exec    = nvkmd_petra_ctx_exec,
   .bind    = nvkmd_petra_ctx_bind,
   .signal  = nvkmd_petra_ctx_signal,
   .flush   = nvkmd_petra_ctx_flush,
   .sync    = nvkmd_petra_ctx_sync,
};

VkResult
nvkmd_petra_create_ctx(struct nvkmd_dev *_dev,
                       struct vk_object_base *log_obj,
                       enum nvkmd_engines engines,
                       struct nvkmd_ctx **ctx_out)
{
   struct nvkmd_petra_dev *dev = nvkmd_petra_dev(_dev);
   struct nvkmd_petra_ctx *ctx = CALLOC_STRUCT(nvkmd_petra_ctx);
   if (!ctx)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   ctx->base.ops       = &nvkmd_petra_ctx_ops;
   ctx->base.dev       = _dev;
   ctx->is_bind        = (engines == NVKMD_ENGINE_BIND);
   ctx->pending_pushes = UTIL_DYNARRAY_INIT;
   simple_mtx_init(&ctx->submit_mtx, mtx_plain);

   if (!ctx->is_bind) {
      uint64_t mask = 0;
      if (engines & NVKMD_ENGINE_COPY)    mask |= PETRANV_ENGINE_COPY;
      if (engines & NVKMD_ENGINE_2D)      mask |= PETRANV_ENGINE_2D;
      if (engines & NVKMD_ENGINE_3D)      mask |= PETRANV_ENGINE_3D;
      if (engines & NVKMD_ENGINE_M2MF)    mask |= PETRANV_ENGINE_I2M;
      if (engines & NVKMD_ENGINE_COMPUTE) mask |= PETRANV_ENGINE_COMPUTE;

      if (!dev->api->CreateChannel(dev->ctx_h, mask, &ctx->chan_h) || !ctx->chan_h) {
         simple_mtx_destroy(&ctx->submit_mtx);
         FREE(ctx);
         return vk_error(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      }

      uint64_t fva = 0;
      if (dev->api->MapFence(dev->ctx_h, ctx->chan_h, &fva) && fva && fva <= (uint64_t)UINTPTR_MAX)
         ctx->fence_page = (volatile uint8_t *)(uintptr_t)fva;
   }

   *ctx_out = &ctx->base;
   return VK_SUCCESS;
}

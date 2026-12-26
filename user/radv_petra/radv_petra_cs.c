/*
 * Copyright © 2026 PetraOS
 * SPDX-License-Identifier: MIT
 */

#include "radv_petra_winsys.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ac_cmdbuf_cp.h"
#include "ac_debug.h"
#include "sid.h"
#include "util/hash_table.h"
#include "util/os_time.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "vk_sync.h"
#include "vk_sync_dummy.h"

struct radv_petra_ib {
   struct radeon_winsys_bo *bo;
   uint64_t va;
   uint32_t cdw;
};

struct radv_petra_cs {
   struct ac_cmdbuf base;
   struct radv_petra_winsys *ws;
   enum amd_ip_type hw_ip;

   struct radeon_winsys_bo *ib_buffer;
   uint8_t *ib_mapped;
   uint64_t ib_va;
   uint32_t ib_size;
   uint32_t *ib_size_ptr;

   struct radv_petra_ib *ib_buffers;
   unsigned num_ib_buffers;
   unsigned max_num_ib_buffers;

   VkResult status;
   struct radv_petra_cs *chained_to;
   bool chain_ib;
   bool is_secondary;

   struct hash_table *annotations;
   uint32_t *last_cp_dma_header;
};

static inline struct radv_petra_cs *
radv_petra_cs(struct ac_cmdbuf *base)
{
   return (struct radv_petra_cs *)base;
}

static inline void
petra_emit_unchecked(struct ac_cmdbuf *cs, uint32_t value)
{
   cs->buf[cs->cdw++] = value;
}

static void
petra_cs_free_annotation(struct hash_entry *entry)
{
   free(entry->data);
}

static enum radeon_bo_domain
radv_petra_cs_domain(const struct radeon_winsys *_ws)
{
   /* Always place command buffers in host-RAM GTT so CPU writes need no BAR0 mapping. */
   return RADEON_DOMAIN_GTT;
}

static unsigned
petra_cs_initial_size(const struct radv_petra_winsys *ws, enum amd_ip_type ip_type)
{
   const uint32_t ib_alignment = MAX2(ws->info.ip[ip_type].ib_alignment, 256u);
   return align(20 * 1024 * 4, ib_alignment);
}

static VkResult
petra_cs_bo_create(struct radv_petra_cs *cs, uint32_t ib_size)
{
   struct radeon_winsys *ws = &cs->ws->base;
   const uint32_t ib_alignment = MAX2(cs->ws->info.ip[cs->hw_ip].ib_alignment, 256u);
   const enum radeon_bo_flag flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_NO_INTERPROCESS_SHARING |
                                     RADEON_FLAG_READ_ONLY | RADEON_FLAG_GL2_BYPASS;
   return ws->buffer_create(ws, ib_size, ib_alignment, RADEON_DOMAIN_GTT, flags, RADV_BO_PRIORITY_CS, 0,
                            &cs->ib_buffer);
}

static VkResult
petra_cs_get_new_ib(struct ac_cmdbuf *_cs, uint32_t ib_size)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);
   VkResult result = petra_cs_bo_create(cs, ib_size);
   if (result != VK_SUCCESS)
      return result;

   cs->ib_mapped = radv_buffer_map(&cs->ws->base, cs->ib_buffer);
   if (!cs->ib_mapped) {
      cs->ws->base.buffer_destroy(&cs->ws->base, cs->ib_buffer);
      cs->ib_buffer = NULL;
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   cs->ib_va = cs->ib_buffer->va;
   cs->ib_size = 0;
   cs->base.buf = (uint32_t *)cs->ib_mapped;
   cs->base.cdw = 0;
   cs->base.reserved_dw = 0;
   cs->base.max_dw = ib_size / 4 - 4;
   cs->last_cp_dma_header = NULL;

   if (cs->chain_ib)
      cs->ib_size_ptr = &cs->ib_size;

   return VK_SUCCESS;
}

static struct ac_cmdbuf *
radv_petra_cs_create(struct radeon_winsys *_ws, enum amd_ip_type ip_type, bool is_secondary)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(_ws);
   struct radv_petra_cs *cs = calloc(1, sizeof(*cs));
   if (!cs)
      return NULL;

   cs->ws = ws;
   cs->hw_ip = ip_type;
   cs->is_secondary = is_secondary;
   cs->status = VK_SUCCESS;
   cs->chain_ib = ws->chain_ib && (ip_type == AMD_IP_GFX || ip_type == AMD_IP_COMPUTE) &&
                  !(is_secondary && !ws->info.can_chain_ib2);

   uint32_t ib_size = petra_cs_initial_size(ws, ip_type);
   if (petra_cs_get_new_ib(&cs->base, ib_size) != VK_SUCCESS) {
      free(cs);
      return NULL;
   }

   return &cs->base;
}

static void
radv_petra_cs_destroy(struct ac_cmdbuf *_cs)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);

   if (cs->annotations)
      _mesa_hash_table_destroy(cs->annotations, petra_cs_free_annotation);

   if (cs->ib_buffer)
      cs->ws->base.buffer_destroy(&cs->ws->base, cs->ib_buffer);

   for (unsigned i = 0; i < cs->num_ib_buffers; i++) {
      if (cs->ib_buffers[i].bo)
         cs->ws->base.buffer_destroy(&cs->ws->base, cs->ib_buffers[i].bo);
   }

   free(cs->ib_buffers);
   free(cs);
}

static void
petra_cs_emit_nops(struct radv_petra_cs *cs, unsigned num_dw)
{
   if (!num_dw)
      return;

   if (num_dw > 1 && (cs->hw_ip == AMD_IP_GFX || cs->hw_ip == AMD_IP_COMPUTE)) {
      petra_emit_unchecked(&cs->base, PKT3(PKT3_NOP, num_dw - 2, 0));
      cs->base.cdw += num_dw - 1;
      return;
   }

   for (unsigned i = 0; i < num_dw; i++)
      petra_emit_unchecked(&cs->base, PKT3_NOP_PAD);
}

static void
petra_cs_add_ib_buffer(struct radv_petra_cs *cs, struct radeon_winsys_bo *bo, uint64_t va, uint32_t cdw)
{
   if (cs->num_ib_buffers == cs->max_num_ib_buffers) {
      unsigned new_max = MAX2(1u, cs->max_num_ib_buffers * 2u);
      struct radv_petra_ib *arr = realloc(cs->ib_buffers, new_max * sizeof(*arr));
      if (!arr) {
         cs->status = VK_ERROR_OUT_OF_HOST_MEMORY;
         return;
      }
      cs->ib_buffers = arr;
      cs->max_num_ib_buffers = new_max;
   }

   cs->ib_buffers[cs->num_ib_buffers].bo = bo;
   cs->ib_buffers[cs->num_ib_buffers].va = va;
   cs->ib_buffers[cs->num_ib_buffers].cdw = cdw;
   cs->num_ib_buffers++;
}

static void
petra_cs_restore_last_ib(struct radv_petra_cs *cs)
{
   if (!cs->num_ib_buffers)
      return;
   struct radv_petra_ib *ib = &cs->ib_buffers[--cs->num_ib_buffers];
   assert(ib->bo);
   cs->ib_buffer = ib->bo;
}

static void
radv_petra_cs_pad(struct ac_cmdbuf *_cs, unsigned leave_dw_space)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);
   const uint32_t pad_dw_mask = cs->ws->info.ip[cs->hw_ip].ib_pad_dw_mask;
   const uint32_t unaligned_dw = (cs->base.cdw + leave_dw_space) & pad_dw_mask;

   if (unaligned_dw)
      petra_cs_emit_nops(cs, pad_dw_mask + 1 - unaligned_dw);
   else if (cs->base.cdw == 0 && leave_dw_space == 0)
      petra_cs_emit_nops(cs, pad_dw_mask + 1);

   assert(((cs->base.cdw + leave_dw_space) & pad_dw_mask) == 0);
}

static VkResult
radv_petra_cs_finalize(struct ac_cmdbuf *_cs)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);

   if (!cs->ib_buffer)
      return cs->status;

   assert(cs->base.cdw <= cs->base.reserved_dw);

   if (cs->chain_ib) {
      radv_petra_cs_pad(_cs, 4);
      petra_cs_emit_nops(cs, 4);
      assert(cs->base.cdw <= ~C_3F3_IB_SIZE);
      *cs->ib_size_ptr |= cs->base.cdw;
   } else {
      radv_petra_cs_pad(_cs, 0);
   }

   petra_cs_add_ib_buffer(cs, cs->ib_buffer, cs->ib_buffer->va,
                          cs->chain_ib ? G_3F3_IB_SIZE(*cs->ib_size_ptr) : cs->base.cdw);

   cs->ib_buffer = NULL;
   cs->chained_to = NULL;

   assert(cs->base.cdw <= cs->base.max_dw + 4);
   return cs->status;
}

static void
radv_petra_cs_grow(struct ac_cmdbuf *_cs, size_t min_size)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);

   if (cs->status != VK_SUCCESS) {
      cs->base.cdw = 0;
      return;
   }

   const uint32_t ib_alignment = MAX2(cs->ws->info.ip[cs->hw_ip].ib_alignment, 256u);
   cs->ws->base.cs_finalize(_cs);

   uint64_t ib_size = MAX2((uint64_t)min_size * 4ull + 16ull, (uint64_t)cs->base.max_dw * 8ull);
   ib_size = align64(MIN2(ib_size, (uint64_t)(~C_3F3_IB_SIZE)), ib_alignment);

   VkResult result = petra_cs_bo_create(cs, (uint32_t)ib_size);
   if (result != VK_SUCCESS) {
      cs->base.cdw = 0;
      cs->status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      petra_cs_restore_last_ib(cs);
      return;
   }

   cs->ib_mapped = radv_buffer_map(&cs->ws->base, cs->ib_buffer);
   if (!cs->ib_mapped) {
      cs->ws->base.buffer_destroy(&cs->ws->base, cs->ib_buffer);
      cs->ib_buffer = NULL;
      cs->base.cdw = 0;
      cs->status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      petra_cs_restore_last_ib(cs);
      return;
   }

   if (cs->chain_ib) {
      cs->base.buf[cs->base.cdw - 4] = PKT3(PKT3_INDIRECT_BUFFER, 2, 0);
      cs->base.buf[cs->base.cdw - 3] = (uint32_t)cs->ib_buffer->va;
      cs->base.buf[cs->base.cdw - 2] = (uint32_t)(cs->ib_buffer->va >> 32);
      cs->base.buf[cs->base.cdw - 1] = S_3F3_CHAIN(1) | S_3F3_VALID(1);
      cs->ib_size_ptr = cs->base.buf + cs->base.cdw - 1;
   }

   cs->base.buf = (uint32_t *)cs->ib_mapped;
   cs->base.cdw = 0;
   cs->base.reserved_dw = 0;
   cs->base.max_dw = (unsigned)(ib_size / 4 - 4);
   cs->last_cp_dma_header = NULL;
}

static void
radv_petra_cs_reset(struct ac_cmdbuf *_cs)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);

   cs->base.cdw = 0;
   cs->base.reserved_dw = 0;
   cs->status = VK_SUCCESS;
   cs->last_cp_dma_header = NULL;
   cs->chained_to = NULL;

   assert(cs->ib_buffer || cs->num_ib_buffers);
   if (!cs->ib_buffer)
      petra_cs_restore_last_ib(cs);

   for (unsigned i = 0; i < cs->num_ib_buffers; i++) {
      if (cs->ib_buffers[i].bo)
         cs->ws->base.buffer_destroy(&cs->ws->base, cs->ib_buffers[i].bo);
   }

   cs->num_ib_buffers = 0;
   cs->ib_va = cs->ib_buffer->va;
   cs->ib_size = 0;
   cs->ib_mapped = radv_buffer_map(&cs->ws->base, cs->ib_buffer);
   cs->base.buf = (uint32_t *)cs->ib_mapped;
   cs->base.max_dw = (unsigned)(radv_petra_winsys_bo(cs->ib_buffer)->alloc_size / 4 - 4);

   if (cs->chain_ib)
      cs->ib_size_ptr = &cs->ib_size;

   if (cs->annotations) {
      _mesa_hash_table_destroy(cs->annotations, petra_cs_free_annotation);
      cs->annotations = NULL;
   }
}

static void
radv_petra_cs_unchain(struct ac_cmdbuf *_cs)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);
   if (!cs->chained_to)
      return;

   assert(_cs->cdw <= _cs->max_dw + 4);
   cs->chained_to = NULL;
   _cs->buf[_cs->cdw - 4] = PKT3(PKT3_NOP, 2, 0);
}

static bool
radv_petra_cs_chain(struct ac_cmdbuf *_cs, struct ac_cmdbuf *_next_cs, bool pre_ena)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);
   struct radv_petra_cs *next_cs = radv_petra_cs(_next_cs);

   if (!cs->chain_ib || !next_cs->chain_ib)
      return false;

   assert(_cs->cdw <= _cs->max_dw + 4);
   cs->chained_to = next_cs;

   _cs->buf[_cs->cdw - 4] = PKT3(PKT3_INDIRECT_BUFFER, 2, 0);
   _cs->buf[_cs->cdw - 3] = (uint32_t)next_cs->ib_va;
   _cs->buf[_cs->cdw - 2] = (uint32_t)(next_cs->ib_va >> 32);
   _cs->buf[_cs->cdw - 1] = S_3F3_CHAIN(1) | S_3F3_VALID(1) | S_3F3_PRE_ENA(pre_ena) | next_cs->ib_size;
   return true;
}

static void
radv_petra_cs_set_last_cp_dma_header(struct ac_cmdbuf *_cs, uint32_t *ib_ptr)
{
   radv_petra_cs(_cs)->last_cp_dma_header = ib_ptr;
}

static uint32_t *
radv_petra_cs_get_last_cp_dma_header(struct ac_cmdbuf *_cs)
{
   return radv_petra_cs(_cs)->last_cp_dma_header;
}

static void
radv_petra_cs_add_buffer(struct ac_cmdbuf *_cs, struct radeon_winsys_bo *_bo)
{
   /* All BOs are always resident in VMID1. */
}

static void
radv_petra_cs_execute_secondary(struct ac_cmdbuf *_parent, struct ac_cmdbuf *_child, bool allow_ib2)
{
   struct radv_petra_cs *parent = radv_petra_cs(_parent);
   struct radv_petra_cs *child = radv_petra_cs(_child);
   const bool use_ib2 = !parent->is_secondary && allow_ib2 && parent->hw_ip == AMD_IP_GFX;

   if (parent->status != VK_SUCCESS || child->status != VK_SUCCESS)
      return;

   if (use_ib2) {
      const uint32_t num_ib2 = child->chain_ib ? 1u : child->num_ib_buffers;
      for (uint32_t i = 0; i < num_ib2; i++) {
         if (parent->base.cdw + 4 > parent->base.max_dw)
            radv_petra_cs_grow(&parent->base, 4);
         if (parent->status != VK_SUCCESS)
            return;

         parent->base.reserved_dw = MAX2(parent->base.reserved_dw, parent->base.cdw + 4);
         ac_emit_cp_indirect_buffer(&parent->base, child->ib_buffers[i].va, child->ib_buffers[i].cdw, 0, false);
      }
   } else {
      for (unsigned i = 0; i < child->num_ib_buffers; i++) {
         struct radv_petra_ib *ib = &child->ib_buffers[i];
         uint32_t cdw = ib->cdw;
         if (child->chain_ib && cdw >= 4)
            cdw -= 4;

         if (parent->base.cdw + cdw > parent->base.max_dw)
            radv_petra_cs_grow(&parent->base, cdw);
         if (parent->status != VK_SUCCESS)
            return;

         parent->base.reserved_dw = MAX2(parent->base.reserved_dw, parent->base.cdw + cdw);
         void *mapped = radv_buffer_map(&parent->ws->base, ib->bo);
         if (!mapped) {
            parent->status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            return;
         }
         memcpy(parent->base.buf + parent->base.cdw, mapped, (size_t)cdw * 4);
         parent->base.cdw += cdw;
      }
   }
}

static void
radv_petra_cs_execute_ib(struct ac_cmdbuf *_cs, struct radeon_winsys_bo *bo, uint64_t va, uint32_t cdw, bool predicate)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);
   const uint64_t ib_va = bo ? bo->va : va;

   if (cs->status != VK_SUCCESS)
      return;

   assert(ib_va && cs->hw_ip == AMD_IP_GFX && cdw <= ~C_3F3_IB_SIZE);
   ac_emit_cp_indirect_buffer(&cs->base, ib_va, cdw, 0, predicate);
}

static void
radv_petra_cs_chain_dgc_ib(struct ac_cmdbuf *_cs, uint64_t va, uint32_t cdw, uint64_t trailer_va, bool predicate)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);
   if (cs->status != VK_SUCCESS)
      return;

   if (cs->hw_ip == AMD_IP_GFX) {
      radv_petra_cs_execute_ib(_cs, NULL, va, cdw, predicate);
   } else {
      const uint32_t chain_data[] = {
         PKT3(PKT3_INDIRECT_BUFFER, 2, 0),
         0,
         0,
         S_3F3_CHAIN(1) | S_3F3_VALID(1),
      };
      ac_emit_cp_write_data(&cs->base, V_371_MICRO_ENGINE, V_371_MEMORY, trailer_va, ARRAY_SIZE(chain_data), chain_data,
                            false);
      uint64_t *ib_va_ptr = (uint64_t *)(cs->base.buf + cs->base.cdw - 3);
      uint32_t *ib_size_ptr = cs->base.buf + cs->base.cdw - 1;

      radv_petra_cs_finalize(_cs);

      _cs->buf[_cs->cdw - 4] = PKT3(PKT3_INDIRECT_BUFFER, 2, 0);
      _cs->buf[_cs->cdw - 3] = (uint32_t)va;
      _cs->buf[_cs->cdw - 2] = (uint32_t)(va >> 32);
      _cs->buf[_cs->cdw - 1] = S_3F3_CHAIN(1) | S_3F3_VALID(1) | cdw;

      uint32_t ib_size = petra_cs_initial_size(cs->ws, cs->hw_ip);
      VkResult result = petra_cs_bo_create(cs, ib_size);
      if (result != VK_SUCCESS) {
         petra_cs_restore_last_ib(cs);
         cs->base.cdw = 0;
         cs->status = result;
         return;
      }
      cs->ib_mapped = radv_buffer_map(&cs->ws->base, cs->ib_buffer);
      if (!cs->ib_mapped) {
         cs->ws->base.buffer_destroy(&cs->ws->base, cs->ib_buffer);
         petra_cs_restore_last_ib(cs);
         cs->base.cdw = 0;
         cs->status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
         return;
      }
      *ib_va_ptr = cs->ib_buffer->va;
      cs->ib_size_ptr = ib_size_ptr;
      cs->base.buf = (uint32_t *)cs->ib_mapped;
      cs->base.cdw = 0;
      cs->base.reserved_dw = 0;
      cs->base.max_dw = ib_size / 4 - 4;
      cs->last_cp_dma_header = NULL;
   }
}

static void
petra_cs_get_cpu_addr(void *data, uint64_t addr, struct ac_addr_info *info)
{
   struct radv_petra_cs *cs = (struct radv_petra_cs *)data;
   info->valid = false;
   info->cpu_addr = NULL;

   for (unsigned i = 0; i < cs->num_ib_buffers; i++) {
      struct radv_petra_ib *ib = &cs->ib_buffers[i];
      uint64_t len = (uint64_t)ib->cdw * 4ull;
      if (addr >= ib->va && addr < ib->va + len) {
         void *mapped = radv_buffer_map(&cs->ws->base, ib->bo);
         if (mapped) {
            info->valid = true;
            info->cpu_addr = (uint8_t *)mapped + (addr - ib->va);
            return;
         }
      }
   }
   if (cs->chained_to)
      petra_cs_get_cpu_addr(cs->chained_to, addr, info);
}

static void
radv_petra_cs_dump(struct ac_cmdbuf *_cs, FILE *file, const int *trace_ids, int trace_id_count,
                   enum radv_cs_dump_type type)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);
   struct radv_petra_winsys *ws = cs->ws;
   if (type == RADV_CS_DUMP_TYPE_CTX_ROLLS)
      return;

   unsigned count = cs->chain_ib ? 1u : cs->num_ib_buffers;
   for (unsigned i = 0; i < count && i < cs->num_ib_buffers; i++) {
      void *mapped = radv_buffer_map(&ws->base, cs->ib_buffers[i].bo);
      if (!mapped)
         continue;
      struct ac_ib_parser parser = {
         .f = file,
         .ib = mapped,
         .num_dw = cs->ib_buffers[i].cdw,
         .trace_ids = trace_ids,
         .trace_id_count = trace_id_count,
         .gfx_level = ws->info.gfx_level,
         .family = ws->info.family,
         .ip_type = cs->hw_ip,
         .addr_callback = petra_cs_get_cpu_addr,
         .addr_callback_data = cs,
         .annotations = cs->annotations,
      };
      ac_parse_ib(&parser, "Petra IB");
   }
}

static void
radv_petra_cs_annotate(struct ac_cmdbuf *_cs, const char *marker)
{
   struct radv_petra_cs *cs = radv_petra_cs(_cs);
   if (!cs->annotations)
      cs->annotations = _mesa_pointer_hash_table_create(NULL);
   if (cs->annotations)
      _mesa_hash_table_insert(cs->annotations, _cs->buf + _cs->cdw, strdup(marker));
}

/* --------------------------------------------------- Context & Submit */

static uint32_t
ip_type_to_ring(enum amd_ip_type ip_type)
{
   return (ip_type == AMD_IP_COMPUTE) ? PETRAGPU_RING_MEC : PETRAGPU_RING_GFX;
}

static VkResult
radv_petra_ctx_create(struct radeon_winsys *_ws, enum radeon_ctx_priority priority, struct radeon_winsys_ctx **out_ctx)
{
   struct radv_petra_winsys *ws = radv_petra_winsys(_ws);
   struct radv_petra_ctx *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   ctx->ws = ws;
   *out_ctx = (struct radeon_winsys_ctx *)ctx;
   return VK_SUCCESS;
}

static void
radv_petra_ctx_destroy(struct radeon_winsys_ctx *_ctx)
{
   free(_ctx);
}

static bool
radv_petra_ctx_wait_idle(struct radeon_winsys_ctx *_ctx, enum amd_ip_type amd_ip_type, int ring_index)
{
   struct radv_petra_ctx *ctx = radv_petra_ctx(_ctx);
   struct radv_petra_winsys *ws = ctx->ws;
   uint32_t ring = ip_type_to_ring(amd_ip_type);

   simple_mtx_lock(&ws->submit_mtx);
   uint64_t fence = ws->last_fence[ring];
   simple_mtx_unlock(&ws->submit_mtx);

   if (!fence)
      return true;
   return radv_petra_fence_wait(ws, fence, os_time_get_nano() + 10000000000ull) == VK_SUCCESS;
}

static int
radv_petra_ctx_set_pstate(struct radeon_winsys_ctx *_ctx, uint32_t pstate, uint64_t timeout)
{
   return 0;
}

static VkResult
petra_flush_ib_batch(struct radv_petra_winsys *ws, uint32_t ring_id, const PetraGpuCsIbAbi *ibs, uint32_t count,
                     uint64_t *out_fence)
{
   if (!count)
      return VK_SUCCESS;

   uint64_t fence = 0;
   if (!ws->api->SubmitCs(ws->ctx_handle, ring_id, ibs, count, &fence)) {
      fprintf(stderr, "radv/petra: PetraGpuSubmitCs(ring=%u, count=%u) failed\n", ring_id, count);
      return VK_ERROR_DEVICE_LOST;
   }

   ws->last_fence[ring_id] = fence;
   *out_fence = fence;
   return VK_SUCCESS;
}

static uint32_t
petra_collect_preamble_ibs(struct ac_cmdbuf **preambles, unsigned count, uint32_t target_ring,
                           PetraGpuCsIbAbi *out, uint32_t max_out)
{
   uint32_t total = 0;
   for (unsigned i = 0; i < count; i++) {
      struct radv_petra_cs *cs = radv_petra_cs(preambles[i]);
      if (ip_type_to_ring(cs->hw_ip) != target_ring)
         continue;
      unsigned n = cs->chain_ib ? 1u : cs->num_ib_buffers;
      for (unsigned j = 0; j < n && j < cs->num_ib_buffers; j++) {
         if (cs->ib_buffers[j].cdw == 0)
            continue;
         if (total < max_out) {
            out[total].ib_va = cs->ib_buffers[j].va;
            out[total].dw_count = cs->ib_buffers[j].cdw;
            out[total].flags = 0;
            total++;
         }
      }
   }
   return total;
}

static VkResult
petra_append_cs_ibs(struct radv_petra_winsys *ws, struct radv_petra_cs *cs, uint32_t *cur_ring,
                    PetraGpuCsIbAbi *batch, uint32_t *batch_count, uint64_t *last_fence,
                    const PetraGpuCsIbAbi *cont_ibs, uint32_t cont_count, uint32_t cont_ring)
{
   uint32_t ring = ip_type_to_ring(cs->hw_ip);
   if (*batch_count > 0 && ring != *cur_ring) {
      VkResult r = petra_flush_ib_batch(ws, *cur_ring, batch, *batch_count, last_fence);
      if (r != VK_SUCCESS)
         return r;
      *batch_count = 0;
   }
   *cur_ring = ring;

   unsigned n = cs->chain_ib ? 1u : cs->num_ib_buffers;
   for (unsigned i = 0; i < n && i < cs->num_ib_buffers; i++) {
      if (cs->ib_buffers[i].cdw == 0)
         continue;
      if (*batch_count == PETRA_MAX_IBS_PER_SUBMIT) {
         VkResult r = petra_flush_ib_batch(ws, *cur_ring, batch, *batch_count, last_fence);
         if (r != VK_SUCCESS)
            return r;
         *batch_count = 0;
      }
      if (*batch_count == 0 && cont_count > 0 && ring == cont_ring) {
         memcpy(batch, cont_ibs, cont_count * sizeof(*cont_ibs));
         *batch_count = cont_count;
      }
      batch[*batch_count].ib_va = cs->ib_buffers[i].va;
      batch[*batch_count].dw_count = cs->ib_buffers[i].cdw;
      batch[*batch_count].flags = 0;
      (*batch_count)++;
   }

   return VK_SUCCESS;
}

static VkResult
radv_petra_cs_submit(struct radeon_winsys_ctx *_ctx, const struct radv_winsys_submit_info *submit, uint32_t wait_count,
                     const struct vk_sync_wait *waits, uint32_t signal_count, const struct vk_sync_signal *signals)
{
   struct radv_petra_ctx *ctx = radv_petra_ctx(_ctx);
   struct radv_petra_winsys *ws = ctx->ws;

   uint32_t default_ring = ip_type_to_ring(submit->ip_type);

   /* Reclaim any deferred BOs whose GPU fences have already completed. */
   radv_petra_bo_gc(ws, false);

   /* Wait for all incoming cross-ring sync dependencies before submitting. */
   for (uint32_t i = 0; i < wait_count; i++) {
      if (waits[i].sync->type == &vk_sync_dummy_type)
         continue;
      VkResult r = radv_petra_sync_wait_for_submit(waits[i].sync, default_ring);
      if (r != VK_SUCCESS)
         return VK_ERROR_DEVICE_LOST;
   }

   uint64_t final_fence = 0;

   simple_mtx_lock(&ws->submit_mtx);

   if (submit->cs_count == 0) {
      final_fence = ws->last_fence[default_ring];
      simple_mtx_unlock(&ws->submit_mtx);

      for (uint32_t i = 0; i < signal_count; i++)
         radv_petra_sync_attach_fence(signals[i].sync, ws, final_fence);
      return VK_SUCCESS;
   }

   PetraGpuCsIbAbi batch[PETRA_MAX_IBS_PER_SUBMIT];
   PetraGpuCsIbAbi cont_ibs[PETRA_MAX_IBS_PER_SUBMIT];
   uint32_t cont_count = 0;
   uint32_t batch_count = 0;
   uint32_t cur_ring = default_ring;
   VkResult result = VK_SUCCESS;

   /* Collect preamble IBs to prepend on every split SubmitCs batch so an intervening
    * submission from another context cannot leave batch 2+ with foreign register state. */
   if (submit->continue_preamble_count > 0) {
      cont_count = petra_collect_preamble_ibs(submit->continue_preamble_cs, submit->continue_preamble_count,
                                              default_ring, cont_ibs, PETRA_MAX_IBS_PER_SUBMIT - 1u);
   } else if (submit->initial_preamble_count > 0) {
      cont_count = petra_collect_preamble_ibs(submit->initial_preamble_cs, submit->initial_preamble_count,
                                              default_ring, cont_ibs, PETRA_MAX_IBS_PER_SUBMIT - 1u);
   }

   for (unsigned i = 0; i < submit->initial_preamble_count; i++) {
      struct radv_petra_cs *cs = radv_petra_cs(submit->initial_preamble_cs[i]);
      if (ws->dump_ibs)
         radv_petra_cs_dump(&cs->base, stderr, NULL, 0, RADV_CS_DUMP_TYPE_PREAMBLE_IBS);
      result = petra_append_cs_ibs(ws, cs, &cur_ring, batch, &batch_count, &final_fence, NULL, 0, default_ring);
      if (result != VK_SUCCESS)
         goto out_unlock;
   }

   for (unsigned i = 0; i < submit->cs_count; i++) {
      struct radv_petra_cs *cs = radv_petra_cs(submit->cs_array[i]);
      if (ws->dump_ibs)
         radv_petra_cs_dump(&cs->base, stderr, NULL, 0, RADV_CS_DUMP_TYPE_MAIN_IBS);
      result = petra_append_cs_ibs(ws, cs, &cur_ring, batch, &batch_count, &final_fence,
                                   cont_ibs, cont_count, default_ring);
      if (result != VK_SUCCESS)
         goto out_unlock;
   }

   for (unsigned i = 0; i < submit->postamble_count; i++) {
      struct radv_petra_cs *cs = radv_petra_cs(submit->postamble_cs[i]);
      if (ws->dump_ibs)
         radv_petra_cs_dump(&cs->base, stderr, NULL, 0, RADV_CS_DUMP_TYPE_POSTAMBLE_IBS);
      result = petra_append_cs_ibs(ws, cs, &cur_ring, batch, &batch_count, &final_fence,
                                   cont_ibs, cont_count, default_ring);
      if (result != VK_SUCCESS)
         goto out_unlock;
   }

   if (batch_count > 0) {
      result = petra_flush_ib_batch(ws, cur_ring, batch, batch_count, &final_fence);
      if (result != VK_SUCCESS)
         goto out_unlock;
   }

   ctx->last_fence[cur_ring] = final_fence;

out_unlock:
   simple_mtx_unlock(&ws->submit_mtx);

   if (result == VK_SUCCESS) {
      for (uint32_t i = 0; i < signal_count; i++)
         radv_petra_sync_attach_fence(signals[i].sync, ws, final_fence);
   }

   return result;
}

void
radv_petra_cs_init_functions(struct radv_petra_winsys *ws)
{
   ws->base.ctx_create = radv_petra_ctx_create;
   ws->base.ctx_destroy = radv_petra_ctx_destroy;
   ws->base.ctx_wait_idle = radv_petra_ctx_wait_idle;
   ws->base.ctx_set_pstate = radv_petra_ctx_set_pstate;
   ws->base.cs_domain = radv_petra_cs_domain;
   ws->base.cs_create = radv_petra_cs_create;
   ws->base.cs_destroy = radv_petra_cs_destroy;
   ws->base.cs_reset = radv_petra_cs_reset;
   ws->base.cs_chain = radv_petra_cs_chain;
   ws->base.cs_unchain = radv_petra_cs_unchain;
   ws->base.cs_finalize = radv_petra_cs_finalize;
   ws->base.cs_grow = radv_petra_cs_grow;
   ws->base.cs_set_last_cp_dma_header = radv_petra_cs_set_last_cp_dma_header;
   ws->base.cs_get_last_cp_dma_header = radv_petra_cs_get_last_cp_dma_header;
   ws->base.cs_submit = radv_petra_cs_submit;
   ws->base.cs_add_buffer = radv_petra_cs_add_buffer;
   ws->base.cs_execute_secondary = radv_petra_cs_execute_secondary;
   ws->base.cs_execute_ib = radv_petra_cs_execute_ib;
   ws->base.cs_chain_dgc_ib = radv_petra_cs_chain_dgc_ib;
   ws->base.cs_dump = radv_petra_cs_dump;
   ws->base.cs_annotate = radv_petra_cs_annotate;
   ws->base.cs_pad = radv_petra_cs_pad;
}

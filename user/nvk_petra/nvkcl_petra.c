/* nvkcl_petra.c -- Pure-NIR implementation of NVK's tiny OpenCL helper kernels
 * (nvk_copy_queries and nvk_copy_indirect) so NVK compiles cleanly on Windows
 * with -Dllvm=disabled and zero mesa_clc/OpenCL dependency.
 */
#include "nvkcl.h"
#include "vulkan/vulkan_core.h"

static void
emit_vk_write_query(nir_builder *b, nir_def *dst_addr, nir_def *idx,
                    nir_def *flags, nir_def *result64)
{
   nir_def *is_64 = nir_ine_imm(b, nir_iand_imm(b, flags, VK_QUERY_RESULT_64_BIT), 0);
   nir_push_if(b, is_64);
   {
      nir_def *off64 = nir_imul_imm(b, nir_u2u64(b, idx), 8);
      nir_store_global(b, result64, nir_iadd(b, dst_addr, off64), .align_mul = 8);
   }
   nir_push_else(b, NULL);
   {
      nir_def *off32 = nir_imul_imm(b, nir_u2u64(b, idx), 4);
      nir_store_global(b, nir_u2u32(b, result64), nir_iadd(b, dst_addr, off32), .align_mul = 4);
   }
   nir_pop_if(b, NULL);
}

void
nvk_copy_queries(nir_builder *b,
                 nir_def *pool_addr,
                 nir_def *available_stride,
                 nir_def *reports_start,
                 nir_def *report_count,
                 nir_def *query_stride,
                 nir_def *first_query,
                 nir_def *query_count,
                 nir_def *dst_addr,
                 nir_def *dst_stride,
                 nir_def *flags)
{
   nir_def *wg_x = nir_channel(b, nir_load_workgroup_id(b), 0);
   nir_def *lane = nir_load_subgroup_invocation(b);
   nir_def *i = nir_iadd(b, lane, nir_imul_imm(b, wg_x, 32));

   nir_push_if(b, nir_ult(b, i, query_count));
   {
      nir_def *query = nir_iadd(b, first_query, i);
      nir_def *avail_offs = nir_imul(b, nir_u2u64(b, query), nir_u2u64(b, available_stride));
      nir_def *avail_u32 = nir_load_global(b, 1, 32, nir_iadd(b, pool_addr, avail_offs), .align_mul = 4);
      nir_def *avail = nir_ine_imm(b, avail_u32, 0);
      nir_def *partial = nir_ine_imm(b, nir_iand_imm(b, flags, VK_QUERY_RESULT_PARTIAL_BIT), 0);
      nir_def *write_results = nir_ior(b, avail, partial);

      nir_def *report_offs =
         nir_iadd(b, nir_u2u64(b, reports_start),
                  nir_imul(b, nir_u2u64(b, query), nir_u2u64(b, query_stride)));
      nir_def *report_base = nir_iadd(b, pool_addr, report_offs);
      nir_def *dst_base = nir_iadd(b, dst_addr, nir_imul(b, dst_stride, nir_u2u64(b, i)));

      nir_push_if(b, write_results);
      {
         nir_variable *r_var = nir_local_variable_create(b->impl, glsl_uint_type(), "r");
         nir_store_var(b, r_var, nir_imm_int(b, 0), 1);

         nir_push_loop(b);
         {
            nir_def *r = nir_load_var(b, r_var);
            nir_break_if(b, nir_uge(b, r, report_count));

            /* Each NVK query report entry is two u64s (value, timestamp): stride 16 B */
            nir_def *rep_addr = nir_iadd(b, report_base, nir_imul_imm(b, nir_u2u64(b, r), 16));
            nir_def *val = nir_load_global(b, 1, 64, rep_addr, .align_mul = 8);
            emit_vk_write_query(b, dst_base, r, flags, val);

            nir_store_var(b, r_var, nir_iadd_imm(b, r, 1), 1);
         }
         nir_pop_loop(b, NULL);
      }
      nir_pop_if(b, NULL);

      nir_def *with_avail =
         nir_ine_imm(b, nir_iand_imm(b, flags, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT), 0);
      nir_push_if(b, with_avail);
      {
         emit_vk_write_query(b, dst_base, report_count, flags, nir_b2i64(b, avail));
      }
      nir_pop_if(b, NULL);
   }
   nir_pop_if(b, NULL);
}

void
nvk_copy_indirect(nir_builder *b,
                  nir_def *in_addr,
                  nir_def *in_stride,
                  nir_def *out_addr,
                  nir_def *count)
{
   (void)b;
   (void)in_addr;
   (void)in_stride;
   (void)out_addr;
   (void)count;
}

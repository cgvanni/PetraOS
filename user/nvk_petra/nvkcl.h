/* nvkcl.h -- Pure-NIR PetraOS Windows replacement for mesa_clc nvkcl.h.
 * Avoids requiring LLVM/libclang OpenCL compilation (mesa_clc) when building
 * NVK with -Dllvm=disabled for PetraOS.
 */
#ifndef NVKCL_PETRA_H
#define NVKCL_PETRA_H 1

#include "nir_builder.h"

void nvk_copy_queries(nir_builder *b,
                      nir_def *pool_addr,
                      nir_def *available_stride,
                      nir_def *reports_start,
                      nir_def *report_count,
                      nir_def *query_stride,
                      nir_def *first_query,
                      nir_def *query_count,
                      nir_def *dst_addr,
                      nir_def *dst_stride,
                      nir_def *flags);

void nvk_copy_indirect(nir_builder *b,
                       nir_def *in_addr,
                       nir_def *in_stride,
                       nir_def *out_addr,
                       nir_def *count);

#endif /* NVKCL_PETRA_H */

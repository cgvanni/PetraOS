/*
 * Copyright © 2026 PetraOS
 * SPDX-License-Identifier: MIT
 */

#ifndef RADV_PETRA_WINSYS_PUBLIC_H
#define RADV_PETRA_WINSYS_PUBLIC_H

#include <stdbool.h>
#include <stdint.h>
#include "util/bitset.h"
#include "radv_radeon_winsys.h"

struct radeon_info;
struct vk_sync_type;

VkResult radv_petra_winsys_query_info(const BITSET_WORD *debug_flags, struct radeon_info *info,
                                      struct vk_sync_type *sync_type, uint32_t *global_priority_mask);

VkResult radv_petra_winsys_create(const struct radeon_info *info, const BITSET_WORD *debug_flags,
                                  uint64_t perftest_flags, struct radeon_winsys **winsys);

bool radv_petra_wsi_can_present(struct radeon_winsys *rws, void *hwnd);
bool radv_petra_wsi_mem_is_presentable(struct radeon_winsys *rws, struct radeon_winsys_bo *bo);
bool radv_petra_wsi_present(struct radeon_winsys *rws, struct radeon_winsys_bo *bo, void *hwnd,
                            uint32_t width, uint32_t height, uint32_t row_pitch,
                            uint32_t format, bool vsync, bool premul_alpha);

#endif /* RADV_PETRA_WINSYS_PUBLIC_H */

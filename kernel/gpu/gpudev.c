/* gpudev.c -- Vendor-neutral GPU lifecycle and display dispatch.
 *
 * The single dispatch point between AMD (amdgpu) and NVIDIA (nvgpu) drivers.
 * Preserves exact AMD-first / NVIDIA-fallback behavior on single- and
 * multi-GPU systems without leaking vendor branches into shared OS code.
 */
#include "gpudev.h"
#include "amdgpu.h"
#include "nvgpu.h"
#include "gui.h"

static const GpuDisplayOps k_amd_disp = {
    .init = amdgpu_disp_init,
    .is_active = amdgpu_disp_is_active,
    .hz = amdgpu_disp_hz,
    .get_rates = amdgpu_disp_get_rates,
    .set_refresh = amdgpu_disp_set_refresh,
    .revert_timing = amdgpu_disp_revert_timing,
    .has_baseline = amdgpu_disp_has_baseline,
    .restore_pending = amdgpu_disp_restore_pending,
    .set_viewport = amdgpu_disp_set_viewport,
    .set_mode = amdgpu_disp_set_mode,
    .pitch = amdgpu_disp_pitch,
    .expected_pitch = amdgpu_disp_expected_pitch,
    .can_set_mode = amdgpu_disp_can_set_mode,
    .get_boot_mode = amdgpu_disp_get_boot_mode,
    .get_live_mode = amdgpu_disp_get_live_mode,
    .list_modes = amdgpu_disp_cmd_mode_list,
    .list_rates = amdgpu_disp_cmd_hz_list,
    .readback_pending = amdgpu_disp_readback_pending,
    .get_info = amdgpu_disp_get_info,
    .status = amdgpu_disp_status,
    .wallpaper_mc = amdgpu_disp_wallpaper_mc,
    .win_alloc = amdgpu_disp_win_alloc,
    .win_free = amdgpu_disp_win_free,
    .win_upload = amdgpu_disp_win_upload,
    .gfx_fence_done = amdgpu_disp_gfx_fence_done,
    .gfx_fence_wait_us = amdgpu_disp_gfx_fence_wait_us,
    .geom_gen = amdgpu_disp_geom_gen,
    .bump_geom_gen = amdgpu_disp_bump_geom_gen,
    .compose = amdgpu_disp_compose,
    .wait_comp = amdgpu_disp_wait_comp,
    .readback_front = amdgpu_disp_readback_front,
    .flip = amdgpu_disp_flip,
    .flip_pending = amdgpu_disp_flip_pending,
    .wait_flip = amdgpu_disp_wait_flip,
    .restore_gop = amdgpu_disp_restore_gop,
    .restore_gop_sync = amdgpu_disp_restore_gop_sync,
};

static const GpuDisplayOps k_nv_disp = {
    .init = nvgpu_comp_init,
    .is_active = nvgpu_disp_is_active,
    .hz = nvgpu_disp_hz,
    .get_rates = nvgpu_disp_get_rates,
    .set_refresh = nvgpu_disp_set_refresh,
    .revert_timing = nvgpu_disp_revert_timing,
    .set_viewport = nvgpu_comp_set_viewport,
    .get_boot_mode = nvgpu_disp_get_boot_mode,
    .get_live_mode = nvgpu_disp_get_live_mode,
    .list_modes = nvgpu_disp_list_modes,
    .list_rates = nvgpu_disp_list_modes,
    .get_info = nvgpu_disp_get_info,
    .status = nvgpu_disp_status,
    .wallpaper_mc = nvgpu_comp_wallpaper_mc,
    .win_alloc = nvgpu_comp_win_alloc,
    .win_free = nvgpu_comp_win_free,
    .win_upload = nvgpu_comp_win_upload,
    .gfx_fence_done = nvgpu_comp_gfx_fence_done,
    .gfx_fence_wait_us = nvgpu_comp_gfx_fence_wait_us,
    .geom_gen = nvgpu_comp_geom_gen,
    .bump_geom_gen = nvgpu_comp_bump_geom_gen,
    .compose = nvgpu_comp_compose,
    .wait_comp = nvgpu_comp_wait_comp,
    .readback_front = nvgpu_comp_readback_front,
    .flip = nvgpu_comp_flip,
    .flip_pending = nvgpu_comp_flip_pending,
    .wait_flip = nvgpu_comp_wait_flip,
    .restore_gop = nvgpu_disp_restore_gop,
    .restore_gop_sync = nvgpu_comp_restore_gop_sync,
};

int gpudev_display_is_nv(void)
{
    if (amdgpu_disp_is_active()) {
        return 0;
    }

    if (nvgpu_disp_is_active() || nvgpu_is_live()) {
        return 1;
    }

    if (nvgpu_is_supported()) {
        AmdGpuInfo ai;

        if (!amdgpu_probe(&ai) || !ai.present) {
            return 1;
        }
    }

    return 0;
}

int gpudev_has_nvk_icd(void) { return (!gpu_has_radv_icd() && nvgpu_has_nvk_icd()) ? 1 : 0; }

const GpuDisplayOps *gpudev_display(void)
{
    return gpudev_display_is_nv() ? &k_nv_disp : &k_amd_disp;
}

void gpudev_boot_init(void)
{
    /* Bring up supported NVIDIA hardware automatically once C: is mounted
       and Dev Mode kexec resume is armed. AMD continues to initialize via wm.c. */
    if (nvgpu_is_supported() && !nvgpu_is_live()) {
        if (!nvgpu_init()) {
            kprintf("gpudev: nvgpu auto-init failed (continuing on UEFI GOP)\n");
        } else {
            wm_gpu_notify_ready();
        }
    }
}

int gpudev_any_active_ctx(void)
{
    return (amdgpu_has_active_ctx() || nvgpu_has_active_ctx()) ? 1 : 0;
}

int gpudev_has_quarantined_ctx(void)
{
    return (amdgpu_has_quarantined_vmid() || nvgpu_has_quarantined_ctx()) ? 1 : 0;
}

void gpudev_proc_exit(struct Process *p)
{
    gpu_proc_exit(p);
    nvgpu_proc_exit(p);
}

int gpudev_proc_is_quarantined(struct Process *p)
{
    return (amdgpu_proc_is_quarantined(p) || nvgpu_proc_is_quarantined(p)) ? 1 : 0;
}

int gpudev_kexec_restore_gop(u32 timeout_ms)
{
    int ok = 1;

    if (!amdgpu_disp_revert_timing_timeout(timeout_ms)) {
        ok = 0;
    }

    amdgpu_disp_restore_gop();

    nvgpu_disp_revert_timing();
    nvgpu_disp_restore_gop();
    return ok;
}

int gpudev_kexec_quiesce(u32 timeout_ms)
{
    int amd_ok = amdgpu_kexec_quiesce(timeout_ms);
    int nv_ok = nvgpu_kexec_quiesce(timeout_ms);
    return (amd_ok && nv_ok) ? 1 : 0;
}

void gpudev_panic_restore_gop(void)
{
    amdgpu_disp_restore_gop();
    nvgpu_disp_restore_gop();
}

int gpudev_query_nv_mem_stat(void *out_abi) { return nvgpu_query_mem_stat(out_abi); }

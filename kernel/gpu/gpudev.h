/* gpudev.h -- Vendor-neutral GPU lifecycle and display dispatch boundary.
 *
 * Isolates shared OS layers (kmain.c, kexec.c, proc.c, wm.c) from per-vendor
 * GPU driver headers so adding or updating a GPU driver (AMD, NVIDIA, Intel)
 * does not tangle vendor branches into shared kernel subsystems.
 */
#pragma once
#include "kernel.h"

struct Process;

/* Shared hardware-accelerated desktop compositor opcodes & LUT descriptor. */
#define GPU_COMP_MAX_OPS 1024
enum {
    WM_COMP_BLIT = 1,    /* opaque 2D rect blit (wallpaper, window body, or Vulkan VRAM) */
    WM_COMP_SHADOW = 2,  /* drop shadow darken using VRAM shadow LUT                     */
    WM_COMP_ROUNDED = 3, /* rounded top/bottom 11px strip with corner/ring LUT + border  */
    WM_COMP_ALPHA = 4,   /* const alpha / WF_ALPHA premul ARGB / LWA_COLORKEY            */
    WM_COMP_CURSOR = 5,  /* <= 24x24 straight-alpha cursor overlay                       */
};

typedef struct GpuCompOp {
    u32 kind;      /* WM_COMP_*                                                    */
    u32 flags;     /* BLIT: bit0=swap_rb; SHADOW: bit0=hi; ALPHA: mode 0/1/2       */
    u64 src_mc;    /* GPU surface handle/VA of source (unused for SHADOW/CURSOR)   */
    i32 dx, dy;    /* destination rect top-left on screen (clipped to screen)      */
    i32 w, h;      /* destination rect width and height (> 0)                      */
    i32 sx, sy;    /* source top-left offset (BLIT/ALPHA/CURSOR) or a-w (ROUNDED)  */
    u32 src_pitch; /* source pitch in pixels                                       */
    /* Extra parameters for SHADOW / ROUNDED / ALPHA / CURSOR: */
    i32 p0, p1, p2, p3; /* SHADOW: cx0,cx1,cy0,cy1; ROUNDED: win_w,win_h; CURSOR: shape */
    i32 p4, p5;         /* SHADOW: wr_y0,wr_y1                                          */
    u32 u0, u1;         /* ROUNDED: border|(galpha<<24); ALPHA: wa, colorkey            */
} GpuCompOp;

typedef struct GpuDispLuts {
    const u8 *shadow_hi;  /* 38*38 u8 */
    const u8 *shadow_lo;  /* 38*38 u8 */
    const u8 *corner;     /* 11*11 u8 */
    const u8 *ring;       /* 11*11 u8 */
    const u32 *cursor;    /* 5*24*24 u32 */
    const u32 *wallpaper; /* width*height u32 (pitch = wp_pitch) */
    u32 wp_pitch;
} GpuDispLuts;

enum {
    DISP_MIN_MODE_WIDTH = 800,
    DISP_MIN_MODE_HEIGHT = 600,
    DISP_MIN_REFRESH_HZ = 24,
    DISP_MAX_REFRESH_HZ = 360,
};

typedef struct GpuDisplayOps {
    int (*init)(u32 *back_px, u32 width, u32 height, u32 pitch, const GpuDispLuts *luts);
    int (*is_active)(void);
    u32 (*hz)(void);
    int (*get_rates)(u32 *out_rates, int max_rates);
    int (*set_refresh)(u32 target_hz);
    int (*revert_timing)(void);
    int (*has_baseline)(void);
    int (*restore_pending)(void);
    int (*set_viewport)(u32 w, u32 h, const u32 *wall_px, u32 wall_pitch);
    int (*set_mode)(u32 width, u32 height, u32 hz, const u32 *wall_pixels, u32 wall_pitch);
    u32 (*pitch)(void);
    u32 (*expected_pitch)(u32 width, u32 height, u32 hz);
    int (*can_set_mode)(u32 width, u32 height);
    void (*get_boot_mode)(u32 *width_out, u32 *height_out, u32 *hz_out);
    void (*get_live_mode)(u32 *width_out, u32 *height_out, u32 *hz_out);
    void (*list_modes)(void);
    void (*list_rates)(void);
    int (*readback_pending)(void);
    void (*get_info)(char *mon_out, usize mon_cap, char *link_out, usize link_cap, u32 *nat_w,
                     u32 *nat_h, u32 *nat_hz);
    void (*status)(char *buf, usize cap);

    /* GPU desktop compositor hooks */
    u64 (*wallpaper_mc)(void);
    u64 (*win_alloc)(u64 bytes);
    void (*win_free)(u64 vram_mc, u64 bytes);
    int (*win_upload)(u64 dst_mc, const u32 *src_px, u32 pitch_px, u32 y0, u32 y1);
    int (*gfx_fence_done)(u64 fence);
    int (*gfx_fence_wait_us)(u64 fence, u32 max_us);
    u64 (*geom_gen)(void);
    void (*bump_geom_gen)(void);
    int (*compose)(const GpuCompOp *ops, int nops, u64 expected_geom_gen);
    int (*wait_comp)(u32 timeout_ms);
    int (*readback_front)(u32 *dst_px, u64 dst_bytes);
    int (*flip)(void);
    int (*flip_pending)(void);
    int (*wait_flip)(u32 timeout_ms);
    void (*restore_gop)(void);
    void (*restore_gop_sync)(void);
} GpuDisplayOps;

/* Active display backend selector (single decision point for wm.c / Settings). */
const GpuDisplayOps *gpudev_display(void);
int gpudev_display_is_nv(void);
int gpudev_has_nvk_icd(void);

/* Cross-vendor GPU lifecycle hooks (called by kmain.c, kexec.c, proc.c). */
void gpudev_boot_init(void);
int gpudev_any_active_ctx(void);
int gpudev_has_quarantined_ctx(void);
void gpudev_proc_exit(struct Process *p);
int gpudev_proc_is_quarantined(struct Process *p);
int gpudev_kexec_restore_gop(u32 timeout_ms);
int gpudev_kexec_quiesce(u32 timeout_ms);
void gpudev_panic_restore_gop(void);
int gpudev_query_nv_mem_stat(void *out_abi);

/* nvgpu_comp.c -- NVIDIA Ampere (GA102) hardware-accelerated desktop compositor
 * using FERMI_TWOD_A (0x902D) + AMPERE_DMA_COPY_B (0xC7B5).
 *
 * Composes the entire desktop (wallpaper, GDI window mirrors, zero-copy Vulkan
 * WSI swapchains, 9-slice drop shadows, anti-aliased rounded corners, alpha/glass
 * overlays, and mouse cursor) into high VRAM, then flips tear-free into the active
 * UEFI GOP linear scanout via Copy Engine (native resolution) or 2D bilinear
 * hardware scaling (lower resolutions).
 */
#include "nvgpu_int.h"

/* ------------------------------------------- FERMI_TWOD_A (0x902D) methods */
/* Register offsets and enum values cross-checked against NVIDIA cl902d.h (MIT). */
#define NV902D_SUBCH 3u

#define NV902D_SET_OBJECT                 0x0000u
#define NV902D_SET_DST_FORMAT             0x0200u
#define NV902D_SET_DST_MEMORY_LAYOUT      0x0204u
#define NV902D_SET_DST_PITCH              0x0214u
#define NV902D_SET_DST_WIDTH              0x0218u
#define NV902D_SET_DST_HEIGHT             0x021Cu
#define NV902D_SET_DST_OFFSET_UPPER       0x0220u
#define NV902D_SET_DST_OFFSET_LOWER       0x0224u
#define NV902D_FLUSH_ROP_MINI_CACHE       0x0228u
#define NV902D_SET_SRC_FORMAT             0x0230u
#define NV902D_SET_SRC_MEMORY_LAYOUT      0x0234u
#define NV902D_INV_TEX_DATA_CACHE         0x0240u
#define NV902D_SET_SRC_PITCH              0x0244u
#define NV902D_SET_SRC_WIDTH              0x0248u
#define NV902D_SET_SRC_HEIGHT             0x024Cu
#define NV902D_SET_SRC_OFFSET_UPPER       0x0250u
#define NV902D_SET_SRC_OFFSET_LOWER       0x0254u
#define NV902D_SET_NUM_PROC_CLUSTERS      0x0260u
#define NV902D_SET_CLIP_X0                0x0280u
#define NV902D_SET_CLIP_Y0                0x0284u
#define NV902D_SET_CLIP_WIDTH             0x0288u
#define NV902D_SET_CLIP_HEIGHT            0x028Cu
#define NV902D_SET_CLIP_ENABLE            0x0290u
#define NV902D_SET_COLOR_KEY_FORMAT       0x0294u
#define NV902D_SET_COLOR_KEY              0x0298u
#define NV902D_SET_COLOR_KEY_ENABLE       0x029Cu
#define NV902D_SET_BETA4                  0x02A8u
#define NV902D_SET_OPERATION              0x02ACu
#define NV902D_SET_DST_COLOR_TO_ZETA      0x02B8u
#define NV902D_SET_RENDER_ENABLE_OVERRIDE 0x02DCu
#define NV902D_SET_PFM_CORRAL_SIZE        0x0884u
#define NV902D_SET_PFM_SAFE_OVERLAP       0x0888u
#define NV902D_SET_PFM_SAMPLE_MODE        0x088Cu
#define NV902D_SET_PFM_DST_X0             0x08B0u
#define NV902D_SET_PFM_DST_Y0             0x08B4u
#define NV902D_SET_PFM_DST_WIDTH          0x08B8u
#define NV902D_SET_PFM_DST_HEIGHT         0x08BCu
#define NV902D_SET_PFM_DU_DX_FRAC         0x08C0u
#define NV902D_SET_PFM_DU_DX_INT          0x08C4u
#define NV902D_SET_PFM_DV_DY_FRAC         0x08C8u
#define NV902D_SET_PFM_DV_DY_INT          0x08CCu
#define NV902D_SET_PFM_SRC_X0_FRAC        0x08D0u
#define NV902D_SET_PFM_SRC_X0_INT         0x08D4u
#define NV902D_SET_PFM_SRC_Y0_FRAC        0x08D8u
#define NV902D_PFM_SRC_Y0_INT             0x08DCu

#define NV902D_FMT_A8R8G8B8                0xCFu
#define NV902D_FMT_A8B8G8R8                0xD5u
#define NV902D_FMT_X8R8G8B8                0xE6u
#define NV902D_FMT_X8B8G8R8                0xF9u
#define NV902D_LAYOUT_PITCH                1u
#define NV902D_CK_FMT_A8R8G8B8             2u
#define NV902D_OP_SRCCOPY                  3u
#define NV902D_OP_BLEND_PREMULT            6u
#define NV902D_SAMPLE_POINT_CORNER         0x01u /* ORIGIN_CORNER | FILTER_POINT    */
#define NV902D_SAMPLE_BILINEAR_CORNER      0x11u /* ORIGIN_CORNER | FILTER_BILINEAR */
#define NV902D_SET_COLOR_KEY_ENABLE_V_TRUE 1u
#define NV902D_SET_PIXELS_FROM_MEMORY_SAFE_OVERLAP_V_TRUE    1u
#define NV902D_SET_RENDER_ENABLE_OVERRIDE_MODE_ALWAYS_RENDER 1u

/* GA102 NVDisplay RG vertical raster counter (same as nvgpu_display.c) */
#define NV_COMP_RG_RASTER_V_CNT(h) (0x616340u + (u32)(h) * 0x800u)

/* ------------------------------------------- Fixed 40-bit Compositor GVA map */
/* All VAs stay strictly inside [0x10_0000_0000 .. 0x50_0000_0000) < (1<<40). */
#define NV_COMP_PB_GVA    0x0000001000000000ull
#define NV_COMP_PB_BYTES  (256ull << 10)
#define NV_COMP_PB_MAX_DW (NV_COMP_PB_BYTES / 4u)

#define NV_COMP_STAGE_GVA   0x0000001001000000ull
#define NV_COMP_STAGE_BYTES (4ull << 20)

#define NV_COMP_GOP_GVA       0x0000001010000000ull
#define NV_COMP_BACK_GVA      0x0000001020000000ull
#define NV_COMP_WP_GVA        0x0000001030000000ull
#define NV_COMP_SPR_GVA       0x0000001040000000ull
#define NV_COMP_SCRATCH_GVA   0x0000001050000000ull
#define NV_COMP_SCRATCH_BYTES (16ull << 20)

#define NV_COMP_WIN_BASE    0x0000002000000000ull
#define NV_COMP_WSI_BASE    0x0000004000000000ull
#define NV_COMP_SLOT_STRIDE 0x0000000004000000ull /* 64 MB per slot */
#define NV_COMP_MAX_WINS    64
#define NV_COMP_MAX_WSI     64

/* Sprite atlas layout: 64 px wide (256-byte pitch), 512 rows tall = 128 KB */
#define NV_SPR_W            64u
#define NV_SPR_H            512u
#define NV_SPR_PITCH_B      (NV_SPR_W * 4u)
#define NV_SPR_BYTES        (NV_SPR_PITCH_B * NV_SPR_H)
#define NV_SPR_CUR_Y(shape) ((u32)(shape) * 24u)
#define NV_SPR_SH_SPAN      37u /* RADIUS(11) + SHADOW(26) */
#define NV_SPR_SH_HI_BASE_Y 128u
#define NV_SPR_SH_LO_BASE_Y 304u
#define NV_SPR_RING_Y       480u
#define NV_COMP_RADIUS      11

typedef struct NcWinSlot {
    int used;
    u64 vram_off;
    u64 alloc_bytes;
    u64 gva;
    u32 vram_pitch_px;
    u32 src_pitch_px;
} NcWinSlot;

typedef struct NcWsiSlot {
    int used;
    void *ctx;
    u64 vram_off;
    u64 bytes;
    u64 gva;
} NcWsiSlot;

/* Lock order: ALWAYS g_nv_mtx before s_nc_mtx; s_nc_mtx is a leaf lock. */
static KMutex s_nc_mtx;
static int s_nc_vblank_chan;
static int s_nc_active;
static NvCtx *s_nc_ctx;
static NvDmaBuf s_nc_pb;
static NvDmaBuf s_nc_stage;

static u64 s_nc_back_vram;
static u64 s_nc_back_bytes;
static u64 s_nc_wp_vram;
static u64 s_nc_wp_bytes;
static u64 s_nc_spr_vram;
static u64 s_nc_scratch_vram;
static u64 s_nc_gop_npages;
static u32 s_nc_rg_vcnt_reg;
static u64 s_nc_last_flip_us;

static u32 s_nc_nat_w, s_nc_nat_h;
static u32 s_nc_log_w, s_nc_log_h;
static u32 s_nc_host_pitch;
static u32 s_nc_back_pitch_px, s_nc_back_pitch_b;
static u32 s_nc_wp_pitch_px, s_nc_wp_pitch_b;
static u32 s_nc_gop_pitch_b;

static u64 s_nc_last_fence;
static u64 s_nc_geom_gen = 1;
static u8 s_nc_corner_inset[NV_COMP_RADIUS];

static NcWinSlot s_nc_wins[NV_COMP_MAX_WINS];
static NcWsiSlot s_nc_wsi[NV_COMP_MAX_WSI];

/* ------------------------------------------- Pushbuffer builder helpers */

typedef struct NcPush {
    u32 *buf;
    u32 dw;
    u32 cap;
    int overflow;
} NcPush;

static void np_init(NcPush *p)
{
    p->buf = (u32 *)s_nc_pb.cpu;
    p->dw = 0;
    p->cap = (u32)NV_COMP_PB_MAX_DW;
    p->overflow = 0;
}

static inline void np_begin(NcPush *p, u32 subch, u32 mthd, u32 cnt)
{
    if (p->dw + 1u + cnt > p->cap) {
        p->overflow = 1;
        return;
    }

    p->buf[p->dw++] = NV_MTHD_INCR(subch, mthd, cnt);
}

static inline void np_data(NcPush *p, u32 v)
{
    if (!p->overflow && p->dw < p->cap) {
        p->buf[p->dw++] = v;
    } else {
        p->overflow = 1;
    }
}

static void np_2d_set_dst(NcPush *p, u32 fmt, u32 pitch_b, u32 w, u32 h, u64 gva)
{
    np_begin(p, NV902D_SUBCH, NV902D_SET_DST_FORMAT, 2u);
    np_data(p, fmt);
    np_data(p, NV902D_LAYOUT_PITCH);

    np_begin(p, NV902D_SUBCH, NV902D_SET_DST_PITCH, 5u);
    np_data(p, pitch_b);
    np_data(p, w);
    np_data(p, h);
    np_data(p, (u32)(gva >> 32));
    np_data(p, (u32)(gva & 0xFFFFFFFFull));
}

static void np_2d_set_src(NcPush *p, u32 fmt, u32 pitch_b, u32 w, u32 h, u64 gva)
{
    np_begin(p, NV902D_SUBCH, NV902D_SET_SRC_FORMAT, 2u);
    np_data(p, fmt);
    np_data(p, NV902D_LAYOUT_PITCH);

    np_begin(p, NV902D_SUBCH, NV902D_SET_SRC_PITCH, 5u);
    np_data(p, pitch_b);
    np_data(p, w);
    np_data(p, h);
    np_data(p, (u32)(gva >> 32));
    np_data(p, (u32)(gva & 0xFFFFFFFFull));
}

static void np_2d_blit_1to1(NcPush *p, i32 dx, i32 dy, i32 w, i32 h, i32 sx, i32 sy)
{
    if (w <= 0 || h <= 0) {
        return;
    }

    np_begin(p, NV902D_SUBCH, NV902D_SET_PFM_SAMPLE_MODE, 1u);
    np_data(p, NV902D_SAMPLE_POINT_CORNER);

    np_begin(p, NV902D_SUBCH, NV902D_SET_PFM_DST_X0, 12u);
    np_data(p, (u32)dx);
    np_data(p, (u32)dy);
    np_data(p, (u32)w);
    np_data(p, (u32)h);
    np_data(p, 0u);      /* DU_DX_FRAC */
    np_data(p, 1u);      /* DU_DX_INT  */
    np_data(p, 0u);      /* DV_DY_FRAC */
    np_data(p, 1u);      /* DV_DY_INT  */
    np_data(p, 0u);      /* SRC_X0_FRAC */
    np_data(p, (u32)sx); /* SRC_X0_INT  */
    np_data(p, 0u);      /* SRC_Y0_FRAC */
    np_data(p, (u32)sy); /* SRC_Y0_INT (trigger) */
}

static void np_2d_blit_scaled(NcPush *p, i32 dx, i32 dy, i32 dw, i32 dh, i32 sx, i32 sy, u64 du_dx,
                              u64 dv_dy, u32 sample_mode)
{
    if (dw <= 0 || dh <= 0) {
        return;
    }

    np_begin(p, NV902D_SUBCH, NV902D_SET_PFM_SAMPLE_MODE, 1u);
    np_data(p, sample_mode);

    np_begin(p, NV902D_SUBCH, NV902D_SET_PFM_DST_X0, 12u);
    np_data(p, (u32)dx);
    np_data(p, (u32)dy);
    np_data(p, (u32)dw);
    np_data(p, (u32)dh);
    np_data(p, (u32)(du_dx & 0xFFFFFFFFull));
    np_data(p, (u32)(du_dx >> 32));
    np_data(p, (u32)(dv_dy & 0xFFFFFFFFull));
    np_data(p, (u32)(dv_dy >> 32));
    np_data(p, 0u);
    np_data(p, (u32)sx);
    np_data(p, 0u);
    np_data(p, (u32)sy);
}

static void nc_clip_blit_1to1(NcPush *p, i32 dx, i32 dy, i32 w, i32 h, i32 sx, i32 sy, i32 ax0,
                              i32 ay0, i32 ax1, i32 ay1)
{
    i32 x0 = dx < ax0 ? ax0 : dx;
    i32 y0 = dy < ay0 ? ay0 : dy;
    i32 x1 = (dx + w) > ax1 ? ax1 : (dx + w);

    i32 y1 = (dy + h) > ay1 ? ay1 : (dy + h);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    np_2d_blit_1to1(p, x0, y0, x1 - x0, y1 - y0, sx + (x0 - dx), sy + (y0 - dy));
}

static void np_ce_copy_2d(NcPush *p, u64 src_gva, u32 src_pitch_b, u64 dst_gva, u32 dst_pitch_b,
                          u32 row_bytes, u32 rows)
{
    if (!row_bytes || !rows) {
        return;
    }

    u32 launch = NVC7B5_LAUNCH_DMA_LINEAR | (rows > 1u ? NVC7B5_LAUNCH_DMA_MULTI_LINE : 0u);
    np_begin(p, NVC7B5_SUBCH, NVC7B5_OFFSET_IN_UPPER, 8u);
    np_data(p, (u32)(src_gva >> 32));
    np_data(p, (u32)(src_gva & 0xFFFFFFFFull));
    np_data(p, (u32)(dst_gva >> 32));
    np_data(p, (u32)(dst_gva & 0xFFFFFFFFull));
    np_data(p, src_pitch_b);
    np_data(p, dst_pitch_b);
    np_data(p, row_bytes);
    np_data(p, rows);

    np_begin(p, NVC7B5_SUBCH, NVC7B5_LAUNCH_DMA, 1u);
    np_data(p, launch);
}

/* Waits until the channel's fence value reaches `fence`: most work ends within
 * NV_COMP_SPIN_US, after which the thread sleeps so that others can run.
 * Caller holds s_nc_mtx. 0 = timeout. */
#define NV_COMP_SPIN_US 300ull

static int nc_wait_fence_locked(NvChannel *ch, u64 fence, u32 timeout_ms)
{
    volatile u64 *fval = (volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF);
    u64 t0 = time_us();
    while (*fval < fence) {
        u64 dt = time_us() - t0;
        if (dt >= (u64)timeout_ms * 1000ull) {
            return 0;
        }

        if (dt < NV_COMP_SPIN_US) {
            _mm_pause();
        } else {
            sched_sleep((void *)ch, 1);
        }
    }
    return 1;
}

/* Submit pushbuffer and wait for completion. Caller holds s_nc_mtx. */
static int nc_submit_and_wait_locked(const NcPush *p, u32 timeout_ms)
{
    if (!s_nc_ctx || !s_nc_ctx->chans[0].used || s_nc_ctx->chans[0].failed) {
        return 0;
    }

    if (p->overflow || p->dw == 0) {
        return 0;
    }

    _mm_sfence();
    PetraNvPushAbi push;
    push.gpu_va = NV_COMP_PB_GVA;
    push.dw_count = p->dw;
    push.flags = PETRANV_PUSH_NO_PREFETCH;

    u64 fence = 0;

    NvChannel *ch = &s_nc_ctx->chans[0];
    if (!nvgpu_chan_submit(s_nc_ctx, ch, &push, 1, &fence)) {
        return 0;
    }

    s_nc_last_fence = fence;

    if (!nc_wait_fence_locked(ch, fence, timeout_ms)) {
        kprintf("nvgpu_comp: channel fence timeout want=%llu got=%llu\n", fence,
                *(volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF));
        ch->failed = 1;
        return 0;
    }

    return 1;
}

/* Upload a host 2D BGRA buffer into a VRAM surface via the 4 MB staging buffer + CE.
 * Caller holds s_nc_mtx. */
static int nc_upload_2d_locked(u64 dst_gva, u32 dst_pitch_b, const u32 *src_px, u32 src_pitch_px,
                               u32 w, u32 y0, u32 y1)
{
    if (!src_px || !w || y0 >= y1 || !src_pitch_px) {
        return 1;
    }

    u32 row_bytes = w * 4u;
    if (row_bytes > dst_pitch_b) {
        row_bytes = dst_pitch_b;
    }

    u32 max_rows = (u32)(NV_COMP_STAGE_BYTES / (u64)row_bytes);
    if (!max_rows) {
        max_rows = 1u;
    }

    u32 cur_y = y0;
    while (cur_y < y1) {
        u32 rows = y1 - cur_y;
        if (rows > max_rows) {
            rows = max_rows;
        }

        u8 *dst_st = (u8 *)s_nc_stage.cpu;

        if (w == src_pitch_px) {
            memcpy(dst_st, src_px + (usize)cur_y * (usize)src_pitch_px,
                   (usize)rows * (usize)row_bytes);
        } else {
            for (u32 r = 0; r < rows; r++) {
                memcpy(dst_st + (usize)r * (usize)row_bytes,
                       src_px + (usize)(cur_y + r) * (usize)src_pitch_px, (usize)row_bytes);
            }
        }

        NcPush p;
        np_init(&p);
        np_ce_copy_2d(&p, NV_COMP_STAGE_GVA, row_bytes, dst_gva + (u64)cur_y * (u64)dst_pitch_b,
                      dst_pitch_b, row_bytes, rows);

        if (!nc_submit_and_wait_locked(&p, 2000u)) {
            return 0;
        }

        cur_y += rows;
    }
    return 1;
}

/* Build the 64x512 pre-baked sprite atlas in s_nc_stage and upload to NV_COMP_SPR_GVA. */
static int nc_build_sprites_locked(const GpuDispLuts *luts)
{
    u32 *atl = (u32 *)s_nc_stage.cpu;
    memset(atl, 0, NV_SPR_BYTES);

    /* 1. Cursors: 5 x 24x24 straight-alpha -> premultiplied A8R8G8B8 */
    if (luts && luts->cursor) {
        for (u32 sh = 0; sh < 5u; sh++) {
            const u32 *cs = luts->cursor + sh * 24u * 24u;
            u32 base_y = NV_SPR_CUR_Y(sh);
            for (u32 y = 0; y < 24u; y++) {
                u32 *dst = atl + (base_y + y) * NV_SPR_W;
                for (u32 x = 0; x < 24u; x++) {
                    u32 px = cs[y * 24u + x];
                    u32 a = (px >> 24) & 0xFFu;
                    u32 r = (((px >> 16) & 0xFFu) * a + 127u) / 255u;
                    u32 g = (((px >> 8) & 0xFFu) * a + 127u) / 255u;
                    u32 b = ((px & 0xFFu) * a + 127u) / 255u;
                    dst[x] = (a << 24) | (r << 16) | (g << 8) | b;
                }
            }
        }
    }

    /* 2. Drop shadows: hi (focused/popup) & lo (unfocused) 8-slice tiles (R=G=B=0, A=lut) */
    for (int lvl = 0; lvl < 2; lvl++) {
        const u8 *lut = luts ? (lvl == 0 ? luts->shadow_hi : luts->shadow_lo) : NULL;
        if (!lut) {
            continue;
        }

        u32 by = (lvl == 0) ? NV_SPR_SH_HI_BASE_Y : NV_SPR_SH_LO_BASE_Y;
        const u32 K = NV_SPR_SH_SPAN + 1u; /* 38 */

        /* TL (by + 0, x=0..36), TR (by + 40, x=0..36), BL (by + 80, x=0..36), BR (by + 128,
         * x=0..36) */
        for (u32 y = 0; y < NV_SPR_SH_SPAN; y++) {
            for (u32 x = 0; x < NV_SPR_SH_SPAN; x++) {
                u32 a_tl = lut[(NV_SPR_SH_SPAN - y) * K + (NV_SPR_SH_SPAN - x)];
                u32 a_tr = lut[(NV_SPR_SH_SPAN - y) * K + (x + 1u)];
                u32 a_bl = lut[(y + 1u) * K + (NV_SPR_SH_SPAN - x)];
                u32 a_br = lut[(y + 1u) * K + (x + 1u)];
                atl[(by + 0u + y) * NV_SPR_W + x] = a_tl << 24;
                atl[(by + 40u + y) * NV_SPR_W + x] = a_tr << 24;
                atl[(by + 80u + y) * NV_SPR_W + x] = a_bl << 24;
                atl[(by + 128u + y) * NV_SPR_W + x] = a_br << 24;
            }
            /* TOP edge (1x37 at x=40, y=by+0..36) & BOT edge (1x37 at x=40, y=by+40..76) */
            atl[(by + 0u + y) * NV_SPR_W + 40u] = (u32)lut[(NV_SPR_SH_SPAN - y) * K] << 24;
            atl[(by + 40u + y) * NV_SPR_W + 40u] = (u32)lut[(y + 1u) * K] << 24;
        }
        /* LEFT edge (37x1 at y=by+120) & RIGHT edge (37x1 at y=by+168) */
        for (u32 x = 0; x < NV_SPR_SH_SPAN; x++) {
            atl[(by + 120u) * NV_SPR_W + x] = (u32)lut[NV_SPR_SH_SPAN - x] << 24;
            atl[(by + 168u) * NV_SPR_W + x] = (u32)lut[x + 1u] << 24;
        }
    }

    /* 3. Rounded-corner AA border rings (4 quadrants of 11x11, premul white tinted by BETA4) */
    memset(s_nc_corner_inset, 0, sizeof s_nc_corner_inset);

    if (luts && luts->corner && luts->ring) {
        for (u32 j = 0; j < NV_COMP_RADIUS; j++) {
            u8 ins = NV_COMP_RADIUS;
            for (u32 x = 0; x < NV_COMP_RADIUS; x++) {
                if (luts->corner[j * NV_COMP_RADIUS + x] >= 128u) {
                    ins = (u8)x;
                    break;
                }
            }
            s_nc_corner_inset[j] = ins;
        }

        for (u32 y = 0; y < NV_COMP_RADIUS; y++) {
            for (u32 x = 0; x < NV_COMP_RADIUS; x++) {
                u32 k_tl = y * NV_COMP_RADIUS + x;
                u32 k_tr = y * NV_COMP_RADIUS + (NV_COMP_RADIUS - 1u - x);
                u32 k_bl = (NV_COMP_RADIUS - 1u - y) * NV_COMP_RADIUS + x;
                u32 k_br = (NV_COMP_RADIUS - 1u - y) * NV_COMP_RADIUS + (NV_COMP_RADIUS - 1u - x);

                u32 ks[4] = {k_tl, k_tr, k_bl, k_br};
                for (u32 q = 0; q < 4u; q++) {
                    u32 k = ks[q];
                    u32 a = ((u32)luts->corner[k] * (u32)luts->ring[k] + 127u) / 255u;
                    atl[(NV_SPR_RING_Y + y) * NV_SPR_W + q * 16u + x] =
                        (a << 24) | (a << 16) | (a << 8) | a;
                }
            }
        }
    }

    NcPush p;
    np_init(&p);
    np_ce_copy_2d(&p, NV_COMP_STAGE_GVA, NV_SPR_PITCH_B, NV_COMP_SPR_GVA, NV_SPR_PITCH_B,
                  NV_SPR_PITCH_B, NV_SPR_H);
    return nc_submit_and_wait_locked(&p, 2000u);
}

/* ------------------------------------------- Lookup & source pitch helpers */

static int nc_resolve_src(u64 src_mc, u32 op_pitch_px, u32 *out_pitch_b, u32 *out_w, u32 *out_h)
{
    if (src_mc == NV_COMP_WP_GVA) {
        *out_pitch_b = s_nc_wp_pitch_b;
        *out_w = s_nc_log_w;
        *out_h = s_nc_log_h;
        return 1;
    }

    if (src_mc >= NV_COMP_WIN_BASE &&
        src_mc < NV_COMP_WIN_BASE + (u64)NV_COMP_MAX_WINS * NV_COMP_SLOT_STRIDE) {
        u32 idx = (u32)((src_mc - NV_COMP_WIN_BASE) / NV_COMP_SLOT_STRIDE);
        if (idx < NV_COMP_MAX_WINS && s_nc_wins[idx].used && s_nc_wins[idx].gva == src_mc) {
            u32 p_px = s_nc_wins[idx].vram_pitch_px;
            if (!p_px) {
                p_px = (op_pitch_px + 15u) & ~15u;
            }

            u32 pb = p_px * 4u;

            u32 max_h = pb ? (u32)(s_nc_wins[idx].alloc_bytes / (u64)pb) : 0u;
            if (max_h > 16384u) {
                max_h = 16384u;
            }

            *out_pitch_b = pb;
            *out_w = p_px;
            *out_h = max_h ? max_h : 1u;
            return 1;
        }

        return 0;
    }

    if (src_mc >= NV_COMP_WSI_BASE &&
        src_mc < NV_COMP_WSI_BASE + (u64)NV_COMP_MAX_WSI * NV_COMP_SLOT_STRIDE) {
        u32 idx = (u32)((src_mc - NV_COMP_WSI_BASE) / NV_COMP_SLOT_STRIDE);
        if (idx < NV_COMP_MAX_WSI && s_nc_wsi[idx].used && s_nc_wsi[idx].gva == src_mc) {
            u32 pb = op_pitch_px * 4u;
            if (!pb) {
                return 0;
            }

            u32 max_h = (u32)(s_nc_wsi[idx].bytes / (u64)pb);
            if (max_h > 16384u) {
                max_h = 16384u;
            }

            *out_pitch_b = pb;
            *out_w = op_pitch_px;
            *out_h = max_h ? max_h : 1u;
            return 1;
        }

        return 0;
    }

    return 0;
}

/* Flush pending pushbuffer commands with WFI so CE (subch 4) and 2D (subch 3)
 * never race on NV_COMP_BACK_GVA or NV_COMP_SCRATCH_GVA. Caller holds s_nc_mtx. */
static int nc_flush_rebind_dst_locked(NcPush *p)
{
    if (p->dw > 0) {
        if (!nc_submit_and_wait_locked(p, 2000u)) {
            return 0;
        }

        np_init(p);
        np_2d_set_dst(p, NV902D_FMT_A8R8G8B8, s_nc_back_pitch_b, s_nc_log_w, s_nc_log_h,
                      NV_COMP_BACK_GVA);
    }

    return 1;
}

/* Re-stride an arbitrary-pitch VRAM source rect into the 64B-aligned NV_COMP_SCRATCH_GVA
 * buffer using AMPERE_DMA_COPY_B (912 GB/s GDDR6X) so FERMI_TWOD_A always sees a 64B pitch. */
static int nc_stage_unaligned(NcPush *p, u64 src_gva, u32 src_pb, i32 sx, i32 sy, i32 w, i32 h,
                              u64 *out_gva, u32 *out_pb, u32 *out_w, u32 *out_h)
{
    if (w <= 0 || h <= 0 || sx < 0 || sy < 0 || !s_nc_scratch_vram) {
        return 0;
    }

    u32 spx = ((u32)w + 15u) & ~15u;

    u32 spb = spx * 4u;
    if ((u64)spb * (u64)h > NV_COMP_SCRATCH_BYTES) {
        return 0;
    }

    /* Wait for prior 2D ops before overwriting scratch, then submit CE copy with WFI
       before the subsequent 2D op reads NV_COMP_SCRATCH_GVA. */
    if (!nc_flush_rebind_dst_locked(p)) {
        return 0;
    }

    u64 src_off = src_gva + (u64)(u32)sy * (u64)src_pb + (u64)(u32)sx * 4ull;
    np_ce_copy_2d(p, src_off, src_pb, NV_COMP_SCRATCH_GVA, spb, (u32)w * 4u, (u32)h);

    if (!nc_flush_rebind_dst_locked(p)) {
        return 0;
    }

    *out_gva = NV_COMP_SCRATCH_GVA;
    *out_pb = spb;
    *out_w = spx;
    *out_h = (u32)h;
    return 1;
}

/* ------------------------------------------- Op emitters (under s_nc_mtx) */

static void nc_emit_shadow(NcPush *p, const GpuCompOp *op)
{
    u32 by = (op->flags & 1u) ? NV_SPR_SH_HI_BASE_Y : NV_SPR_SH_LO_BASE_Y;
    i32 cx0 = op->p0, cx1 = op->p1, cy0 = op->p2, cy1 = op->p3;
    i32 wr_y0 = op->p4, wr_y1 = op->p5;
    const i32 S = (i32)NV_SPR_SH_SPAN; /* 37 */

    np_2d_set_src(p, NV902D_FMT_A8R8G8B8, NV_SPR_PITCH_B, NV_SPR_W, NV_SPR_H, NV_COMP_SPR_GVA);
    np_begin(p, NV902D_SUBCH, NV902D_SET_BETA4, 2u);
    np_data(p, 0xFFFFFFFFu);
    np_data(p, NV902D_OP_BLEND_PREMULT);

    /* Pre-clip every shadow slice to op's dirty rect so all GPU coords are >= 0. */
    i32 ax0 = op->dx, ay0 = op->dy, ax1 = op->dx + op->w, ay1 = op->dy + op->h;

    /* 4 corner 37x37 tiles */
    nc_clip_blit_1to1(p, cx0 - S, cy0 - S, S, S, 0, (i32)(by + 0u), ax0, ay0, ax1, ay1);
    nc_clip_blit_1to1(p, cx1, cy0 - S, S, S, 0, (i32)(by + 40u), ax0, ay0, ax1, ay1);
    nc_clip_blit_1to1(p, cx0 - S, cy1, S, S, 0, (i32)(by + 80u), ax0, ay0, ax1, ay1);
    nc_clip_blit_1to1(p, cx1, cy1, S, S, 0, (i32)(by + 128u), ax0, ay0, ax1, ay1);

    /* Left & Right vertical edge strips (37x1 stretched vertically; DV_DY=1 keeps step > 0) */
    if (cy1 > cy0) {
        i32 vy0 = cy0 < ay0 ? ay0 : cy0;

        i32 vy1 = cy1 > ay1 ? ay1 : cy1;
        if (vy0 < vy1) {
            i32 lx0 = (cx0 - S) < ax0 ? ax0 : (cx0 - S);

            i32 lx1 = cx0 > ax1 ? ax1 : cx0;
            if (lx0 < lx1) {
                np_2d_blit_scaled(p, lx0, vy0, lx1 - lx0, vy1 - vy0, lx0 - (cx0 - S),
                                  (i32)(by + 120u), 1ull << 32, 1ull, NV902D_SAMPLE_POINT_CORNER);
            }

            i32 rx0 = cx1 < ax0 ? ax0 : cx1;

            i32 rx1 = (cx1 + S) > ax1 ? ax1 : (cx1 + S);
            if (rx0 < rx1) {
                np_2d_blit_scaled(p, rx0, vy0, rx1 - rx0, vy1 - vy0, rx0 - cx1, (i32)(by + 168u),
                                  1ull << 32, 1ull, NV902D_SAMPLE_POINT_CORNER);
            }
        }
    }

    /* Top & Bottom horizontal edge strips (1x37 stretched horizontally; DU_DX=1 keeps step > 0) */
    if (cx1 > cx0) {
        i32 hx0 = cx0 < ax0 ? ax0 : cx0;

        i32 hx1 = cx1 > ax1 ? ax1 : cx1;
        if (hx0 < hx1) {
            i32 ty0 = (cy0 - S) < ay0 ? ay0 : (cy0 - S);

            i32 ty1 = cy0 < wr_y0 ? cy0 : wr_y0;
            if (ty1 > ay1) {
                ty1 = ay1;
            }

            if (ty0 < ty1) {
                np_2d_blit_scaled(p, hx0, ty0, hx1 - hx0, ty1 - ty0, 40,
                                  (i32)(by + 0u) + (ty0 - (cy0 - S)), 1ull, 1ull << 32,
                                  NV902D_SAMPLE_POINT_CORNER);
            }

            i32 by0 = cy1 > wr_y1 ? cy1 : wr_y1;
            if (by0 < ay0) {
                by0 = ay0;
            }

            i32 by1 = (cy1 + S) > ay1 ? ay1 : (cy1 + S);
            if (by0 < by1) {
                np_2d_blit_scaled(p, hx0, by0, hx1 - hx0, by1 - by0, 40,
                                  (i32)(by + 40u) + (by0 - cy1), 1ull, 1ull << 32,
                                  NV902D_SAMPLE_POINT_CORNER);
            }
        }
    }
}

static void nc_emit_rounded(NcPush *p, const GpuCompOp *op)
{
    u32 src_pb = 0, src_w = 0, src_h = 0;
    if (!nc_resolve_src(op->src_mc, op->src_pitch, &src_pb, &src_w, &src_h)) {
        return;
    }

    i32 win_w = op->p0, win_h = op->p1;
    i32 win_x0 = op->dx - op->sx;
    i32 win_y0 = op->dy - op->sy;
    i32 win_x1 = win_x0 + win_w;
    i32 win_y1 = win_y0 + win_h;
    u32 border = op->u0 & 0xFFFFFFu;
    u32 galpha = (op->u0 >> 24) & 0xFFu;
    int swap_rb = (op->flags & 1u) != 0;

    u32 fmt = (galpha < 255u) ? (swap_rb ? NV902D_FMT_X8B8G8R8 : NV902D_FMT_X8R8G8B8)
                              : (swap_rb ? NV902D_FMT_A8B8G8R8 : NV902D_FMT_A8R8G8B8);

    u64 src_gva = op->src_mc;
    i32 src_base_x = op->p2 - op->dx;
    i32 src_base_y = op->p3 - op->dy;

    if ((src_pb & 63u) != 0) {
        if (!nc_stage_unaligned(p, op->src_mc, src_pb, op->p2, op->p3, op->w, op->h, &src_gva,
                                &src_pb, &src_w, &src_h)) {
            return;
        }

        src_base_x = -op->dx;
        src_base_y = -op->dy;
    }

    np_2d_set_src(p, fmt, src_pb, src_w, src_h, src_gva);

    if (galpha < 255u) {
        u32 b4 = (galpha << 24) | (galpha << 16) | (galpha << 8) | galpha;
        np_begin(p, NV902D_SUBCH, NV902D_SET_BETA4, 2u);
        np_data(p, b4);
        np_data(p, NV902D_OP_BLEND_PREMULT);
    } else {
        np_begin(p, NV902D_SUBCH, NV902D_SET_OPERATION, 1u);
        np_data(p, NV902D_OP_SRCCOPY);
    }

    i32 ax0 = op->dx, ay0 = op->dy, ax1 = op->dx + op->w, ay1 = op->dy + op->h;

    /* Emit body spans row-by-row (merging contiguous rows with identical inset). */
    i32 y = ay0;
    while (y < ay1) {
        i32 wy = y - win_y0;
        i32 j = (wy < NV_COMP_RADIUS) ? wy
                                      : ((win_h - 1 - wy < NV_COMP_RADIUS) ? (win_h - 1 - wy) : -1);
        i32 ins = (j >= 0 && j < NV_COMP_RADIUS) ? (i32)s_nc_corner_inset[j] : 0;

        i32 run_end = y + 1;
        while (run_end < ay1) {
            i32 nwy = run_end - win_y0;
            i32 nj = (nwy < NV_COMP_RADIUS)
                         ? nwy
                         : ((win_h - 1 - nwy < NV_COMP_RADIUS) ? (win_h - 1 - nwy) : -1);

            i32 nins = (nj >= 0 && nj < NV_COMP_RADIUS) ? (i32)s_nc_corner_inset[nj] : 0;
            if (nins != ins) {
                break;
            }

            run_end++;
        }

        i32 rx0 = win_x0 + ins;
        i32 rx1 = win_x1 - ins;

        if (rx0 < ax0) {
            rx0 = ax0;
        }

        if (rx1 > ax1) {
            rx1 = ax1;
        }

        if (rx0 < rx1) {
            np_2d_blit_1to1(p, rx0, y, rx1 - rx0, run_end - y, rx0 + src_base_x, y + src_base_y);
        }

        y = run_end;
    }

    /* Overlay anti-aliased rounded corner border rings (11x11 per visible corner). */
    const i32 R = NV_COMP_RADIUS;
    int hit_tl = (win_x0 < ax1 && win_x0 + R > ax0 && win_y0 < ay1 && win_y0 + R > ay0);
    int hit_tr = (win_x1 - R < ax1 && win_x1 > ax0 && win_y0 < ay1 && win_y0 + R > ay0);
    int hit_bl = (win_x0 < ax1 && win_x0 + R > ax0 && win_y1 - R < ay1 && win_y1 > ay0);
    int hit_br = (win_x1 - R < ax1 && win_x1 > ax0 && win_y1 - R < ay1 && win_y1 > ay0);

    if (hit_tl || hit_tr || hit_bl || hit_br) {
        np_2d_set_src(p, NV902D_FMT_A8R8G8B8, NV_SPR_PITCH_B, NV_SPR_W, NV_SPR_H, NV_COMP_SPR_GVA);
        np_begin(p, NV902D_SUBCH, NV902D_SET_BETA4, 2u);
        np_data(p, 0xFF000000u | border);
        np_data(p, NV902D_OP_BLEND_PREMULT);

        if (hit_tl) {
            nc_clip_blit_1to1(p, win_x0, win_y0, R, R, 0, (i32)NV_SPR_RING_Y, ax0, ay0, ax1, ay1);
        }

        if (hit_tr) {
            nc_clip_blit_1to1(p, win_x1 - R, win_y0, R, R, 16, (i32)NV_SPR_RING_Y, ax0, ay0, ax1,
                              ay1);
        }

        if (hit_bl) {
            nc_clip_blit_1to1(p, win_x0, win_y1 - R, R, R, 32, (i32)NV_SPR_RING_Y, ax0, ay0, ax1,
                              ay1);
        }

        if (hit_br) {
            nc_clip_blit_1to1(p, win_x1 - R, win_y1 - R, R, R, 48, (i32)NV_SPR_RING_Y, ax0, ay0,
                              ax1, ay1);
        }
    }
}

/* ------------------------------------------- Public GpuDisplayOps backend */

int nvgpu_comp_is_active(void) { return s_nc_active && nvgpu_is_live(); }

void nvgpu_comp_get_logical_size(u32 *width_out, u32 *height_out)
{
    if (width_out) {
        *width_out = (s_nc_active && s_nc_log_w) ? s_nc_log_w : 0u;
    }

    if (height_out) {
        *height_out = (s_nc_active && s_nc_log_h) ? s_nc_log_h : 0u;
    }
}

/* After a channel timeout the GPU may still access the compositor's memory: its
 * VRAM, buffers and page tables stay allocated, and only the references go. */
static void nc_abandon_memory(void)
{
    memset(&s_nc_pb, 0, sizeof s_nc_pb);
    memset(&s_nc_stage, 0, sizeof s_nc_stage);
    memset(s_nc_wins, 0, sizeof s_nc_wins);
    memset(s_nc_wsi, 0, sizeof s_nc_wsi);
    s_nc_back_vram = s_nc_wp_vram = s_nc_spr_vram = s_nc_scratch_vram = 0;
    kprintf("nvgpu: compositor channel did not go idle; its memory is retained\n");
}

int nvgpu_comp_init(u32 *back_px, u32 width, u32 height, u32 pitch, const GpuDispLuts *luts)
{
    if (!nvgpu_is_live() || !g_nv_vram_hi || !nvgpu_disp_gop_found()) {
        return 0;
    }

    if (!width || !height || width > 4096u || height > 4096u || !pitch) {
        return 0;
    }

    kmutex_lock(&g_nv_mtx);
    kmutex_lock(&s_nc_mtx);

    if (s_nc_active) {
        kmutex_unlock(&s_nc_mtx);
        kmutex_unlock(&g_nv_mtx);
        return 1;
    }

    u32 back_pitch_px = (width + 15u) & ~15u; /* 64-byte aligned for FERMI_TWOD_A */
    u32 back_pitch_b = back_pitch_px * 4u;
    u64 fb_bytes = ((u64)back_pitch_b * (u64)height + PAGE_SIZE - 1ull) & ~(PAGE_SIZE - 1ull);
    u64 gop_pitch_b = (u64)g_boot.fb_pitch * 4ull;
    u64 gop_bytes = (gop_pitch_b * (u64)g_boot.fb_height + PAGE_SIZE - 1ull) & ~(PAGE_SIZE - 1ull);

    u64 gop_vram_off = nvgpu_disp_gop_vram_off();
    if (!gop_pitch_b || !gop_bytes || (gop_vram_off & 0xFFFull)) {
        kmutex_unlock(&s_nc_mtx);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    u64 cpages = (sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE;

    NvCtx *c = (NvCtx *)pages_alloc(cpages, 1);
    if (!c) {
        goto fail;
    }

    c->live = 1;

    if (!nvgpu_rm_ctx_alloc(c)) {
        goto fail_ctx;
    }

    if (!nv_dma_alloc(&s_nc_pb, NV_COMP_PB_BYTES) ||
        !nv_dma_alloc(&s_nc_stage, NV_COMP_STAGE_BYTES)) {
        goto fail_dma;
    }

    u64 pb_pages[NV_COMP_PB_BYTES / PAGE_SIZE];
    for (u64 i = 0; i < s_nc_pb.npages; i++) {
        pb_pages[i] = s_nc_pb.pa + i * PAGE_SIZE;
    }

    u64 *st_pages =
        (u64 *)pages_alloc(((s_nc_stage.npages * 8ull) + PAGE_SIZE - 1ull) / PAGE_SIZE, 1);
    if (!st_pages) {
        goto fail_dma;
    }

    for (u64 i = 0; i < s_nc_stage.npages; i++) {
        st_pages[i] = s_nc_stage.pa + i * PAGE_SIZE;
    }

    u32 coh_ro = PETRANV_VM_COHERENT | PETRANV_VM_VOLATILE;
    u32 coh_rw = PETRANV_VM_WRITE | PETRANV_VM_COHERENT | PETRANV_VM_VOLATILE;
    int vm_ok =
        nvgpu_vm_map_sysmem(&c->vm, NV_COMP_PB_GVA, pb_pages, s_nc_pb.npages, 0, coh_ro) &&
        nvgpu_vm_map_sysmem(&c->vm, NV_COMP_STAGE_GVA, st_pages, s_nc_stage.npages, 0, coh_rw);
    pages_free(st_pages, ((s_nc_stage.npages * 8ull) + PAGE_SIZE - 1ull) / PAGE_SIZE);

    if (!vm_ok) {
        goto fail_dma;
    }

    /* Allocate high-VRAM surfaces (leaving the 192 MB BAR1 pool free for Vulkan apps). */
    s_nc_back_vram = nv_vram_alloc_blk(g_nv_vram_hi, fb_bytes, 65536ull);
    s_nc_wp_vram = nv_vram_alloc_blk(g_nv_vram_hi, fb_bytes, 65536ull);
    s_nc_spr_vram = nv_vram_alloc_blk(g_nv_vram_hi, NV_SPR_BYTES, 65536ull);

    s_nc_scratch_vram = nv_vram_alloc_blk(g_nv_vram_hi, NV_COMP_SCRATCH_BYTES, 65536ull);
    if (s_nc_back_vram == ~0ull || s_nc_wp_vram == ~0ull || s_nc_spr_vram == ~0ull ||
        s_nc_scratch_vram == ~0ull) {
        goto fail_vram;
    }

    s_nc_back_bytes = fb_bytes;
    s_nc_wp_bytes = fb_bytes;
    s_nc_gop_npages = gop_bytes >> 12;

    if (!nvgpu_vm_map_vram(&c->vm, NV_COMP_GOP_GVA, gop_vram_off, s_nc_gop_npages, 0,
                           PETRANV_VM_WRITE) ||
        !nvgpu_vm_map_vram(&c->vm, NV_COMP_BACK_GVA, s_nc_back_vram, fb_bytes >> 12, 0,
                           PETRANV_VM_WRITE) ||
        !nvgpu_vm_map_vram(&c->vm, NV_COMP_WP_GVA, s_nc_wp_vram, fb_bytes >> 12, 0,
                           PETRANV_VM_WRITE) ||
        !nvgpu_vm_map_vram(&c->vm, NV_COMP_SPR_GVA, s_nc_spr_vram, NV_SPR_BYTES >> 12, 0,
                           PETRANV_VM_WRITE) ||
        !nvgpu_vm_map_vram(&c->vm, NV_COMP_SCRATCH_GVA, s_nc_scratch_vram,
                           NV_COMP_SCRATCH_BYTES >> 12, 0, PETRANV_VM_WRITE)) {
        goto fail_vram;
    }

    if (!nvgpu_chan_create(c, &c->chans[0], 0, PETRANV_ENGINE_2D | PETRANV_ENGINE_COPY)) {
        goto fail_vram;
    }

    s_nc_ctx = c;
    s_nc_nat_w = width;
    s_nc_nat_h = height;
    s_nc_log_w = width;
    s_nc_log_h = height;
    s_nc_host_pitch = pitch;
    s_nc_back_pitch_px = back_pitch_px;
    s_nc_back_pitch_b = back_pitch_b;
    s_nc_wp_pitch_px = back_pitch_px;
    s_nc_wp_pitch_b = back_pitch_b;
    s_nc_gop_pitch_b = (u32)gop_pitch_b;
    s_nc_last_fence = 0;
    s_nc_geom_gen++;

    /* One-time engine subchannel binding and default 2D state initialization. */
    NcPush p;
    np_init(&p);
    np_begin(&p, NVC7B5_SUBCH, NVC56F_SET_OBJECT, 1u);
    np_data(&p, NV_CLS_DMA_COPY_B);

    np_begin(&p, NV902D_SUBCH, NV902D_SET_OBJECT, 1u);
    np_data(&p, NV_CLS_TWOD_A);
    np_begin(&p, NV902D_SUBCH, NV902D_SET_NUM_PROC_CLUSTERS, 1u);
    np_data(&p, 0u);
    np_begin(&p, NV902D_SUBCH, NV902D_SET_DST_COLOR_TO_ZETA, 1u);
    np_data(&p, 0u);
    np_begin(&p, NV902D_SUBCH, NV902D_SET_OPERATION, 1u);
    np_data(&p, NV902D_OP_SRCCOPY);
    np_begin(&p, NV902D_SUBCH, NV902D_SET_CLIP_ENABLE, 1u);
    np_data(&p, 0u);
    np_begin(&p, NV902D_SUBCH, NV902D_SET_COLOR_KEY_ENABLE, 1u);
    np_data(&p, 0u);
    np_begin(&p, NV902D_SUBCH, NV902D_SET_PFM_CORRAL_SIZE, 1u);
    np_data(&p, 0x3Fu);
    np_begin(&p, NV902D_SUBCH, NV902D_SET_PFM_SAFE_OVERLAP, 1u);
    np_data(&p, NV902D_SET_PIXELS_FROM_MEMORY_SAFE_OVERLAP_V_TRUE);
    np_begin(&p, NV902D_SUBCH, NV902D_SET_RENDER_ENABLE_OVERRIDE, 1u);
    np_data(&p, NV902D_SET_RENDER_ENABLE_OVERRIDE_MODE_ALWAYS_RENDER);

    if (!nc_submit_and_wait_locked(&p, 3000u)) {
        goto fail_chan;
    }

    /* Upload pre-baked sprites, initial wallpaper, and initial backbuffer. */
    if (!nc_build_sprites_locked(luts)) {
        goto fail_chan;
    }

    if (luts && luts->wallpaper && luts->wp_pitch) {
        if (!nc_upload_2d_locked(NV_COMP_WP_GVA, s_nc_wp_pitch_b, luts->wallpaper, luts->wp_pitch,
                                 width, 0u, height)) {
            goto fail_chan;
        }
    }

    if (back_px) {
        if (!nc_upload_2d_locked(NV_COMP_BACK_GVA, s_nc_back_pitch_b, back_px, pitch, width, 0u,
                                 height)) {
            goto fail_chan;
        }
    }

    /* Probe live GA102 RG scanline counter so VBlank sync never stalls for 20 ms on a static reg.
     */
    s_nc_rg_vcnt_reg = 0u;
    s_nc_last_flip_us = 0ull;

    if (g_nv_bar0) {
        u32 head = nvgpu_disp_head_id();
        static const u32 k_rg_offs[] = {0x616340u, 0x616344u, 0x616348u,
                                        0x61634Cu, 0x616310u, 0x616314u};
        u32 v0[6];
        for (int i = 0; i < 6; i++) {
            v0[i] = nv_rd32(k_rg_offs[i] + head * 0x800u) & 0xFFFFu;
        }
        udelay(1500);
        for (int i = 0; i < 6; i++) {
            u32 reg = k_rg_offs[i] + head * 0x800u;

            u32 v1 = nv_rd32(reg) & 0xFFFFu;
            if (v1 != v0[i] && v1 <= height + 512u && v0[i] <= height + 512u) {
                s_nc_rg_vcnt_reg = reg;
                kprintf("nvgpu: RG scanline counter at 0x%x (%u -> %u)\n", reg, v0[i], v1);
                break;
            }
        }

        if (!s_nc_rg_vcnt_reg) {
            kprintf("nvgpu: RG scanline probe static (0x616340=%u 0x616344=%u); using 60Hz timer "
                    "pacing\n",
                    v0[0], v0[1]);
        }
    }

    s_nc_active = 1;
    kprintf("nvgpu: GPU desktop compositor active (%ux%u, FERMI_TWOD_A + CE, chid=%u)\n", width,
            height, c->chans[0].chid);
    kmutex_unlock(&s_nc_mtx);
    kmutex_unlock(&g_nv_mtx);
    return 1;

fail_chan:
    s_nc_ctx = NULL;

    if (c->chans[0].failed) {
        nc_abandon_memory();
        nvgpu_rm_ctx_free(c);
        goto fail_ctx;
    }

    nvgpu_chan_destroy(c, &c->chans[0]);
fail_vram:
    if (s_nc_back_vram && s_nc_back_vram != ~0ull) {
        nv_vram_free_blk(g_nv_vram_hi, s_nc_back_vram);
    }

    if (s_nc_wp_vram && s_nc_wp_vram != ~0ull) {
        nv_vram_free_blk(g_nv_vram_hi, s_nc_wp_vram);
    }

    if (s_nc_spr_vram && s_nc_spr_vram != ~0ull) {
        nv_vram_free_blk(g_nv_vram_hi, s_nc_spr_vram);
    }

    if (s_nc_scratch_vram && s_nc_scratch_vram != ~0ull) {
        nv_vram_free_blk(g_nv_vram_hi, s_nc_scratch_vram);
    }

    s_nc_back_vram = s_nc_wp_vram = s_nc_spr_vram = s_nc_scratch_vram = 0;
fail_dma:
    nvgpu_rm_ctx_free(c);
    nvgpu_vm_destroy(&c->vm);
    nv_dma_free(&s_nc_pb);
    nv_dma_free(&s_nc_stage);
fail_ctx:
    pages_free(c, cpages);
fail:
    kprintf("nvgpu: GPU desktop compositor init failed (continuing on CPU framebuffer)\n");
    kmutex_unlock(&s_nc_mtx);
    kmutex_unlock(&g_nv_mtx);
    return 0;
}

void nvgpu_comp_shutdown(void)
{
    kmutex_lock(&g_nv_mtx);
    kmutex_lock(&s_nc_mtx);

    if (!s_nc_ctx) {
        s_nc_active = 0;
        kmutex_unlock(&s_nc_mtx);
        kmutex_unlock(&g_nv_mtx);
        return;
    }

    s_nc_active = 0;
    NvCtx *c = s_nc_ctx;
    s_nc_ctx = NULL;

    u64 cpages = (sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE;

    if (c->chans[0].used) {
        if (c->chans[0].failed ||
            (s_nc_last_fence && !nvgpu_chan_wait(&c->chans[0], s_nc_last_fence, 2000u))) {
            nc_abandon_memory();
            nvgpu_rm_ctx_free(c);
            pages_free(c, cpages);
            kmutex_unlock(&s_nc_mtx);
            kmutex_unlock(&g_nv_mtx);
            return;
        }

        nvgpu_chan_destroy(c, &c->chans[0]);
    }

    for (int i = 0; i < NV_COMP_MAX_WINS; i++) {
        if (!s_nc_wins[i].used) {
            continue;
        }

        if (g_nv_vram_hi && s_nc_wins[i].vram_off) {
            nv_vram_free_blk(g_nv_vram_hi, s_nc_wins[i].vram_off);
        }

        memset(&s_nc_wins[i], 0, sizeof s_nc_wins[i]);
    }
    memset(s_nc_wsi, 0, sizeof s_nc_wsi);

    if (g_nv_vram_hi) {
        if (s_nc_back_vram) {
            nv_vram_free_blk(g_nv_vram_hi, s_nc_back_vram);
        }

        if (s_nc_wp_vram) {
            nv_vram_free_blk(g_nv_vram_hi, s_nc_wp_vram);
        }

        if (s_nc_spr_vram) {
            nv_vram_free_blk(g_nv_vram_hi, s_nc_spr_vram);
        }

        if (s_nc_scratch_vram) {
            nv_vram_free_blk(g_nv_vram_hi, s_nc_scratch_vram);
        }
    }

    s_nc_back_vram = s_nc_wp_vram = s_nc_spr_vram = s_nc_scratch_vram = 0;

    nvgpu_rm_ctx_free(c);
    nvgpu_vm_destroy(&c->vm);
    nv_dma_free(&s_nc_pb);
    nv_dma_free(&s_nc_stage);

    pages_free(c, cpages);

    kmutex_unlock(&s_nc_mtx);
    kmutex_unlock(&g_nv_mtx);
}

int nvgpu_comp_set_viewport(u32 w, u32 h, const u32 *wall_px, u32 wall_pitch)
{
    if (!w || !h || w > s_nc_nat_w || h > s_nc_nat_h) {
        return 0;
    }

    kmutex_lock(&s_nc_mtx);

    if (!s_nc_active || !s_nc_ctx || s_nc_ctx->chans[0].failed) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    u32 new_pitch_px = (w + 15u) & ~15u;

    u32 new_pitch_b = new_pitch_px * 4u;
    if ((u64)new_pitch_b * (u64)h > s_nc_back_bytes) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    s_nc_log_w = w;
    s_nc_log_h = h;
    s_nc_back_pitch_px = new_pitch_px;
    s_nc_back_pitch_b = new_pitch_b;
    s_nc_wp_pitch_px = new_pitch_px;
    s_nc_wp_pitch_b = new_pitch_b;

    int ok = 1;

    if (wall_px && wall_pitch) {
        ok = nc_upload_2d_locked(NV_COMP_WP_GVA, s_nc_wp_pitch_b, wall_px, wall_pitch, w, 0u, h);
    }

    s_nc_geom_gen++;
    kmutex_unlock(&s_nc_mtx);
    return ok;
}

u64 nvgpu_comp_wallpaper_mc(void) { return s_nc_active ? NV_COMP_WP_GVA : 0ull; }

u64 nvgpu_comp_win_alloc(u64 bytes)
{
    if (!s_nc_active || !bytes || bytes > (56ull << 20)) {
        return 0;
    }

    /* Pad allocation slightly so 64-byte row stride alignment always fits. */
    u64 alloc_b = bytes + (bytes >> 3) + (128ull << 10);

    alloc_b = (alloc_b + PAGE_SIZE - 1ull) & ~(PAGE_SIZE - 1ull);
    if (alloc_b > NV_COMP_SLOT_STRIDE) {
        alloc_b = NV_COMP_SLOT_STRIDE;
    }

    kmutex_lock(&g_nv_mtx);

    if (!g_nv_vram_hi || !s_nc_active) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    u64 vram_off = nv_vram_alloc_blk(g_nv_vram_hi, alloc_b, PAGE_SIZE);
    if (vram_off == ~0ull) {
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    kmutex_lock(&s_nc_mtx);
    int slot = -1;
    for (int i = 0; i < NV_COMP_MAX_WINS; i++) {
        if (!s_nc_wins[i].used) {
            slot = i;
            break;
        }
    }

    if (slot < 0 || !s_nc_active || !s_nc_ctx) {
        kmutex_unlock(&s_nc_mtx);
        nv_vram_free_blk(g_nv_vram_hi, vram_off);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    u64 gva = NV_COMP_WIN_BASE + (u64)slot * NV_COMP_SLOT_STRIDE;
    if (!nvgpu_vm_map_vram(&s_nc_ctx->vm, gva, vram_off, alloc_b >> 12, 0, PETRANV_VM_WRITE) ||
        !nvgpu_vm_flush_tlb(&s_nc_ctx->vm)) {
        nvgpu_vm_unmap(&s_nc_ctx->vm, gva, alloc_b >> 12);
        kmutex_unlock(&s_nc_mtx);
        nv_vram_free_blk(g_nv_vram_hi, vram_off);
        kmutex_unlock(&g_nv_mtx);
        return 0;
    }

    s_nc_wins[slot].used = 1;
    s_nc_wins[slot].vram_off = vram_off;
    s_nc_wins[slot].alloc_bytes = alloc_b;
    s_nc_wins[slot].gva = gva;
    s_nc_wins[slot].vram_pitch_px = 0;
    s_nc_wins[slot].src_pitch_px = 0;

    kmutex_unlock(&s_nc_mtx);
    kmutex_unlock(&g_nv_mtx);
    return gva;
}

void nvgpu_comp_win_free(u64 vram_mc, u64 bytes)
{
    (void)bytes;

    if (vram_mc < NV_COMP_WIN_BASE ||
        vram_mc >= NV_COMP_WIN_BASE + (u64)NV_COMP_MAX_WINS * NV_COMP_SLOT_STRIDE) {
        return;
    }

    u32 idx = (u32)((vram_mc - NV_COMP_WIN_BASE) / NV_COMP_SLOT_STRIDE);
    if (idx >= NV_COMP_MAX_WINS) {
        return;
    }

    u64 vram_off = 0;
    kmutex_lock(&g_nv_mtx);
    kmutex_lock(&s_nc_mtx);

    if (s_nc_wins[idx].used && s_nc_wins[idx].gva == vram_mc) {
        if (s_nc_ctx) {
            nvgpu_vm_unmap(&s_nc_ctx->vm, s_nc_wins[idx].gva, s_nc_wins[idx].alloc_bytes >> 12);
            (void)nvgpu_vm_flush_tlb(&s_nc_ctx->vm);
        }

        vram_off = s_nc_wins[idx].vram_off;
        memset(&s_nc_wins[idx], 0, sizeof s_nc_wins[idx]);
    }

    kmutex_unlock(&s_nc_mtx);

    if (vram_off && g_nv_vram_hi) {
        nv_vram_free_blk(g_nv_vram_hi, vram_off);
    }

    kmutex_unlock(&g_nv_mtx);
}

int nvgpu_comp_win_upload(u64 dst_mc, const u32 *src_px, u32 pitch_px, u32 y0, u32 y1)
{
    if (!src_px || !pitch_px || y0 >= y1) {
        return 1;
    }

    if (dst_mc < NV_COMP_WIN_BASE ||
        dst_mc >= NV_COMP_WIN_BASE + (u64)NV_COMP_MAX_WINS * NV_COMP_SLOT_STRIDE) {
        return -1;
    }

    u32 idx = (u32)((dst_mc - NV_COMP_WIN_BASE) / NV_COMP_SLOT_STRIDE);
    if (idx >= NV_COMP_MAX_WINS) {
        return -1;
    }

    kmutex_lock(&s_nc_mtx);

    if (!s_nc_active || !s_nc_ctx || s_nc_ctx->chans[0].failed) {
        kmutex_unlock(&s_nc_mtx);
        return -1;
    }

    NcWinSlot *sl = &s_nc_wins[idx];
    if (!sl->used || sl->gva != dst_mc) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    u32 vp_px = (pitch_px + 15u) & ~15u;

    u32 vp_b = vp_px * 4u;
    if ((u64)y1 * (u64)vp_b > sl->alloc_bytes) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    sl->vram_pitch_px = vp_px;
    sl->src_pitch_px = pitch_px;

    int ok = nc_upload_2d_locked(dst_mc, vp_b, src_px, pitch_px, pitch_px, y0, y1);
    int failed = s_nc_ctx->chans[0].failed;
    kmutex_unlock(&s_nc_mtx);
    return ok ? 1 : (failed ? -1 : 0);
}

/* NVK waits on its own Vulkan timeline/queue fence before calling PetraNvPresentWindow,
   so gfx_fence is always 0 (already retired on GPU). */
int nvgpu_comp_gfx_fence_done(u64 fence)
{
    (void)fence;
    return 1;
}

int nvgpu_comp_gfx_fence_wait_us(u64 fence, u32 max_us)
{
    (void)fence;
    (void)max_us;
    return 1;
}

u64 nvgpu_comp_geom_gen(void) { return s_nc_geom_gen; }

void nvgpu_comp_bump_geom_gen(void) { s_nc_geom_gen++; }

/* Map a Ring-3 Vulkan swapchain VRAM range into the compositor's GMMU (cached).
 * Caller may hold g_nv_mtx (never acquires g_nv_mtx). */
u64 nvgpu_comp_map_wsi(void *ctx, u64 vram_off, u64 bytes)
{
    if (!ctx || !bytes || (vram_off & 0xFFFull)) {
        return 0;
    }

    u64 aligned = (bytes + PAGE_SIZE - 1ull) & ~(PAGE_SIZE - 1ull);
    if (aligned > NV_COMP_SLOT_STRIDE) {
        return 0;
    }

    kmutex_lock(&s_nc_mtx);

    if (!s_nc_active || !s_nc_ctx) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    int free_slot = -1;
    for (int i = 0; i < NV_COMP_MAX_WSI; i++) {
        if (!s_nc_wsi[i].used) {
            if (free_slot < 0) {
                free_slot = i;
            }

            continue;
        }

        if (s_nc_wsi[i].ctx == ctx && s_nc_wsi[i].vram_off == vram_off) {
            if (s_nc_wsi[i].bytes >= aligned) {
                u64 gva = s_nc_wsi[i].gva;
                kmutex_unlock(&s_nc_mtx);
                return gva;
            }

            /* Grow existing mapping in place */
            nvgpu_vm_unmap(&s_nc_ctx->vm, s_nc_wsi[i].gva, s_nc_wsi[i].bytes >> 12);
            free_slot = i;
            s_nc_wsi[i].used = 0;
            break;
        }
    }

    if (free_slot < 0) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    u64 gva = NV_COMP_WSI_BASE + (u64)free_slot * NV_COMP_SLOT_STRIDE;
    if (!nvgpu_vm_map_vram(&s_nc_ctx->vm, gva, vram_off, aligned >> 12, 0, 0u) ||
        !nvgpu_vm_flush_tlb(&s_nc_ctx->vm)) {
        nvgpu_vm_unmap(&s_nc_ctx->vm, gva, aligned >> 12);
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    s_nc_wsi[free_slot].used = 1;
    s_nc_wsi[free_slot].ctx = ctx;
    s_nc_wsi[free_slot].vram_off = vram_off;
    s_nc_wsi[free_slot].bytes = aligned;
    s_nc_wsi[free_slot].gva = gva;
    kmutex_unlock(&s_nc_mtx);
    return gva;
}

/* Unmap cached WSI VRAM slots for a context or specific VRAM range.
 * Caller may hold g_nv_mtx (never acquires g_nv_mtx). */
void nvgpu_comp_unmap_wsi(void *ctx, u64 vram_off, u64 size)
{
    if (!ctx) {
        return;
    }

    kmutex_lock(&s_nc_mtx);

    if (!s_nc_ctx) {
        kmutex_unlock(&s_nc_mtx);
        return;
    }

    int unmapped = 0;
    for (int i = 0; i < NV_COMP_MAX_WSI; i++) {
        if (!s_nc_wsi[i].used || s_nc_wsi[i].ctx != ctx) {
            continue;
        }

        int match = (size == ~0ull) || (s_nc_wsi[i].vram_off < vram_off + size &&
                                        s_nc_wsi[i].vram_off + s_nc_wsi[i].bytes > vram_off);
        if (match) {
            nvgpu_vm_unmap(&s_nc_ctx->vm, s_nc_wsi[i].gva, s_nc_wsi[i].bytes >> 12);
            memset(&s_nc_wsi[i], 0, sizeof s_nc_wsi[i]);
            unmapped = 1;
        }
    }

    if (unmapped) {
        (void)nvgpu_vm_flush_tlb(&s_nc_ctx->vm);
    }

    kmutex_unlock(&s_nc_mtx);
}

int nvgpu_comp_compose(const GpuCompOp *ops, int nops, u64 expected_geom_gen)
{
    if (!ops || nops <= 0) {
        return 1;
    }

    kmutex_lock(&s_nc_mtx);

    if (!s_nc_active || !s_nc_ctx || s_nc_ctx->chans[0].failed) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    if (s_nc_geom_gen != expected_geom_gen) {
        kmutex_unlock(&s_nc_mtx);
        return -1;
    }

    NcPush p;
    np_init(&p);

    /* Configure compositor VRAM backbuffer as 2D destination. */
    np_2d_set_dst(&p, NV902D_FMT_A8R8G8B8, s_nc_back_pitch_b, s_nc_log_w, s_nc_log_h,
                  NV_COMP_BACK_GVA);

    for (int i = 0; i < nops; i++) {
        const GpuCompOp *op = &ops[i];
        if (op->w <= 0 || op->h <= 0) {
            continue;
        }

        /* Flush pushbuffer mid-frame if nearing capacity so huge frames never overflow. */
        if (p.dw + 512u >= p.cap) {
            if (!nc_submit_and_wait_locked(&p, 2000u)) {
                kmutex_unlock(&s_nc_mtx);
                return 0;
            }

            np_init(&p);
            np_2d_set_dst(&p, NV902D_FMT_A8R8G8B8, s_nc_back_pitch_b, s_nc_log_w, s_nc_log_h,
                          NV_COMP_BACK_GVA);
        }

        switch (op->kind) {
        case WM_COMP_BLIT: {
            u32 spb = 0, sw = 0, sh = 0;
            if (!nc_resolve_src(op->src_mc, op->src_pitch, &spb, &sw, &sh)) {
                break;
            }

            if ((spb & 63u) != 0) {
                if (!(op->flags & 1u)) {
                    /* Direct arbitrary-pitch GDDR6X CE copy into backbuffer (WFI-fenced vs 2D). */
                    if (!nc_flush_rebind_dst_locked(&p)) {
                        kmutex_unlock(&s_nc_mtx);
                        return 0;
                    }

                    u64 src_off =
                        op->src_mc + (u64)(u32)op->sy * (u64)spb + (u64)(u32)op->sx * 4ull;
                    u64 dst_off = NV_COMP_BACK_GVA + (u64)(u32)op->dy * (u64)s_nc_back_pitch_b +
                                  (u64)(u32)op->dx * 4ull;
                    np_ce_copy_2d(&p, src_off, spb, dst_off, s_nc_back_pitch_b, (u32)op->w * 4u,
                                  (u32)op->h);

                    if (!nc_flush_rebind_dst_locked(&p)) {
                        kmutex_unlock(&s_nc_mtx);
                        return 0;
                    }

                    break;
                }

                u64 sgva = 0;
                if (!nc_stage_unaligned(&p, op->src_mc, spb, op->sx, op->sy, op->w, op->h, &sgva,
                                        &spb, &sw, &sh)) {
                    break;
                }

                np_2d_set_src(&p, NV902D_FMT_A8B8G8R8, spb, sw, sh, sgva);
                np_begin(&p, NV902D_SUBCH, NV902D_SET_OPERATION, 1u);
                np_data(&p, NV902D_OP_SRCCOPY);
                np_2d_blit_1to1(&p, op->dx, op->dy, op->w, op->h, 0, 0);
                break;
            }

            u32 fmt = (op->flags & 1u) ? NV902D_FMT_A8B8G8R8 : NV902D_FMT_A8R8G8B8;
            np_2d_set_src(&p, fmt, spb, sw, sh, op->src_mc);
            np_begin(&p, NV902D_SUBCH, NV902D_SET_OPERATION, 1u);
            np_data(&p, NV902D_OP_SRCCOPY);
            np_2d_blit_1to1(&p, op->dx, op->dy, op->w, op->h, op->sx, op->sy);
            break;
        }
        case WM_COMP_ALPHA: {
            u32 spb = 0, sw = 0, sh = 0;
            if (!nc_resolve_src(op->src_mc, op->src_pitch, &spb, &sw, &sh)) {
                break;
            }

            u32 mode = op->flags & 3u;

            u32 wa = op->u0 & 0xFFu;
            if (wa == 0u) {
                break;
            }

            u32 b4 = (wa << 24) | (wa << 16) | (wa << 8) | wa;

            u64 sgva = op->src_mc;
            i32 sx = op->sx, sy = op->sy;

            if ((spb & 63u) != 0) {
                if (!nc_stage_unaligned(&p, op->src_mc, spb, sx, sy, op->w, op->h, &sgva, &spb, &sw,
                                        &sh)) {
                    break;
                }

                sx = 0;
                sy = 0;
            }

            if (mode == 1u) {
                /* Premultiplied ARGB (WF_ALPHA or premul Vulkan WSI popup) */
                np_2d_set_src(&p, NV902D_FMT_A8R8G8B8, spb, sw, sh, sgva);
                np_begin(&p, NV902D_SUBCH, NV902D_SET_BETA4, 2u);
                np_data(&p, b4);
                np_data(&p, NV902D_OP_BLEND_PREMULT);
                np_2d_blit_1to1(&p, op->dx, op->dy, op->w, op->h, sx, sy);
            } else if (mode == 2u) {
                /* Color-key cutout (+ optional global alpha) */
                u32 ck = 0xFF000000u | (op->u1 & 0xFFFFFFu);
                np_2d_set_src(&p, NV902D_FMT_X8R8G8B8, spb, sw, sh, sgva);
                np_begin(&p, NV902D_SUBCH, NV902D_SET_COLOR_KEY_FORMAT, 3u);
                np_data(&p, NV902D_CK_FMT_A8R8G8B8);
                np_data(&p, ck);
                np_data(&p, NV902D_SET_COLOR_KEY_ENABLE_V_TRUE);

                if (wa == 255u) {
                    np_begin(&p, NV902D_SUBCH, NV902D_SET_OPERATION, 1u);
                    np_data(&p, NV902D_OP_SRCCOPY);
                } else {
                    np_begin(&p, NV902D_SUBCH, NV902D_SET_BETA4, 2u);
                    np_data(&p, b4);
                    np_data(&p, NV902D_OP_BLEND_PREMULT);
                }

                np_2d_blit_1to1(&p, op->dx, op->dy, op->w, op->h, sx, sy);
                np_begin(&p, NV902D_SUBCH, NV902D_SET_COLOR_KEY_ENABLE, 1u);
                np_data(&p, 0u);
            } else {
                /* Constant alpha (WF_GLASS or w->alpha < 255): X8R8G8B8 forces src.a = 1.0 */
                np_2d_set_src(&p, NV902D_FMT_X8R8G8B8, spb, sw, sh, sgva);
                np_begin(&p, NV902D_SUBCH, NV902D_SET_BETA4, 2u);
                np_data(&p, b4);
                np_data(&p, NV902D_OP_BLEND_PREMULT);
                np_2d_blit_1to1(&p, op->dx, op->dy, op->w, op->h, sx, sy);
            }

            break;
        }
        case WM_COMP_SHADOW: nc_emit_shadow(&p, op); break;
        case WM_COMP_ROUNDED: nc_emit_rounded(&p, op); break;
        case WM_COMP_CURSOR: {
            u32 shape = (u32)op->p0;
            if (shape >= 5u) {
                shape = 0u;
            }

            np_2d_set_src(&p, NV902D_FMT_A8R8G8B8, NV_SPR_PITCH_B, NV_SPR_W, NV_SPR_H,
                          NV_COMP_SPR_GVA);
            np_begin(&p, NV902D_SUBCH, NV902D_SET_BETA4, 2u);
            np_data(&p, 0xFFFFFFFFu);
            np_data(&p, NV902D_OP_BLEND_PREMULT);
            np_2d_blit_1to1(&p, op->dx, op->dy, op->w, op->h, op->sx,
                            (i32)NV_SPR_CUR_Y(shape) + op->sy);
            break;
        }
        default: break;
        }
    }

    int ok = nc_submit_and_wait_locked(&p, 2000u);
    if (!ok) {
        kprintf("nvgpu_comp: compose failed (nops=%d dw=%u)\n", nops, p.dw);
    }

    kmutex_unlock(&s_nc_mtx);
    return ok ? 1 : 0;
}

int nvgpu_comp_wait_comp(u32 timeout_ms)
{
    kmutex_lock(&s_nc_mtx);

    if (!s_nc_active || !s_nc_ctx || !s_nc_ctx->chans[0].used) {
        kmutex_unlock(&s_nc_mtx);
        return 1;
    }

    NvChannel *ch = &s_nc_ctx->chans[0];
    if (ch->failed) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    int ok = nc_wait_fence_locked(ch, s_nc_last_fence, timeout_ms);
    kmutex_unlock(&s_nc_mtx);
    return ok;
}

int nvgpu_comp_readback_front(u32 *dst_px, u64 dst_bytes)
{
    if (!dst_px || dst_bytes == 0ull) {
        return 0;
    }

    kmutex_lock(&s_nc_mtx);

    if (!s_nc_active || !s_nc_ctx || s_nc_ctx->chans[0].failed) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    u32 w = s_nc_log_w, h = s_nc_log_h;
    u32 row_bytes = w * 4u;
    u64 required_bytes = (u64)s_nc_host_pitch * (u64)h * 4ull;

    if (h == 0u || w == 0u || dst_bytes < required_bytes) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    u32 max_rows = (u32)(NV_COMP_STAGE_BYTES / (u64)row_bytes);
    if (!max_rows) {
        max_rows = 1u;
    }

    u32 cur_y = 0;
    int ok = 1;
    while (cur_y < h) {
        u32 rows = h - cur_y;
        if (rows > max_rows) {
            rows = max_rows;
        }

        NcPush p;
        np_init(&p);
        np_ce_copy_2d(&p, NV_COMP_BACK_GVA + (u64)cur_y * (u64)s_nc_back_pitch_b, s_nc_back_pitch_b,
                      NV_COMP_STAGE_GVA, row_bytes, row_bytes, rows);

        if (!nc_submit_and_wait_locked(&p, 2000u)) {
            ok = 0;
            break;
        }

        const u8 *src_st = (const u8 *)s_nc_stage.cpu;
        for (u32 r = 0; r < rows; r++) {
            memcpy(dst_px + (usize)(cur_y + r) * (usize)s_nc_host_pitch,
                   src_st + (usize)r * (usize)row_bytes, (usize)row_bytes);
        }
        cur_y += rows;
    }

    kmutex_unlock(&s_nc_mtx);
    return ok;
}

int nvgpu_comp_flip(void)
{
    if (!s_nc_active) {
        return 0;
    }

    /* Sleep-friendly VBlank sync BEFORE taking s_nc_mtx so WSI calls never stall. */
    if (s_nc_rg_vcnt_reg && g_nv_bar0) {
        u32 disp_h = s_nc_nat_h ? s_nc_nat_h : (u32)g_boot.fb_height;
        u64 deadline = time_us() + 18000ull;
        u32 prev_v = nv_rd32(s_nc_rg_vcnt_reg) & 0xFFFFu;
        while (time_us() < deadline) {
            u32 cur_v = nv_rd32(s_nc_rg_vcnt_reg) & 0xFFFFu;
            if (cur_v < prev_v || cur_v >= disp_h) {
                break;
            }

            prev_v = cur_v;

            if (cur_v + 160u < disp_h) {
                sched_sleep(&s_nc_vblank_chan, 1);
            } else {
                _mm_pause();
            }
        }
    } else if (s_nc_last_flip_us) {
        /* Fallback 60 Hz pacing when RG scanline counter is unavailable. */
        u64 period = 1000000ull / (u64)nvgpu_disp_hz();

        u64 elapsed = time_us() - s_nc_last_flip_us;
        if (elapsed + 1500ull < period) {
            sched_sleep(&s_nc_vblank_chan, (u64)((period - elapsed) / 1000ull));
        }
    }

    kmutex_lock(&s_nc_mtx);

    if (!s_nc_active || !s_nc_ctx || s_nc_ctx->chans[0].failed) {
        kmutex_unlock(&s_nc_mtx);
        return 0;
    }

    NcPush p;
    np_init(&p);

    if (s_nc_log_w == s_nc_nat_w && s_nc_log_h == s_nc_nat_h) {
        /* Native resolution: single GDDR6X Copy Engine VRAM->VRAM transfer (~16 us). */
        np_ce_copy_2d(&p, NV_COMP_BACK_GVA, s_nc_back_pitch_b, NV_COMP_GOP_GVA, s_nc_gop_pitch_b,
                      s_nc_nat_w * 4u, s_nc_nat_h);
    } else {
        /* Reduced logical resolution: FERMI_TWOD_A hardware bilinear fullscreen scale. */
        u64 du_dx = ((u64)s_nc_log_w << 32) / (u64)s_nc_nat_w;
        u64 dv_dy = ((u64)s_nc_log_h << 32) / (u64)s_nc_nat_h;
        np_2d_set_dst(&p, NV902D_FMT_A8R8G8B8, s_nc_gop_pitch_b, s_nc_nat_w, s_nc_nat_h,
                      NV_COMP_GOP_GVA);
        np_2d_set_src(&p, NV902D_FMT_A8R8G8B8, s_nc_back_pitch_b, s_nc_log_w, s_nc_log_h,
                      NV_COMP_BACK_GVA);
        np_begin(&p, NV902D_SUBCH, NV902D_SET_OPERATION, 1u);
        np_data(&p, NV902D_OP_SRCCOPY);
        np_2d_blit_scaled(&p, 0, 0, (i32)s_nc_nat_w, (i32)s_nc_nat_h, 0, 0, du_dx, dv_dy,
                          NV902D_SAMPLE_BILINEAR_CORNER);
    }

    int ok = nc_submit_and_wait_locked(&p, 2000u);
    if (ok) {
        s_nc_last_flip_us = time_us();
        nvgpu_disp_note_flip(s_nc_log_w, s_nc_log_h);
    }

    kmutex_unlock(&s_nc_mtx);
    return ok ? 1 : 0;
}

int nvgpu_comp_flip_pending(void) { return 0; }

int nvgpu_comp_wait_flip(u32 timeout_ms) { return nvgpu_comp_wait_comp(timeout_ms); }

void nvgpu_comp_restore_gop_sync(void)
{
    nvgpu_comp_shutdown();
    nvgpu_disp_restore_gop();
}

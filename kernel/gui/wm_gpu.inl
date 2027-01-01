/* wm_gpu.inl -- GPU-native desktop compositor & zero-copy Vulkan WSI support.
 * Included once by kernel/gui/wm.c.
 */

#define GPU_FREE_Q_CAP  64
#define SURF_FREE_Q_CAP 16

typedef struct GpuFreeItem {
    u64 mc;
    u64 bytes;
} GpuFreeItem;

static GpuFreeItem s_gpu_free_q[GPU_FREE_Q_CAP];
static u32 s_gpu_free_head, s_gpu_free_cnt;

static Surface s_surf_free_q[SURF_FREE_Q_CAP];
static u32 s_surf_free_head, s_surf_free_cnt;
static int s_gpu_mirror_fail_streak;
static int s_wm_upload_pending; /* 1 while a timed-out SDMA0 mirror upload is still in flight */

enum {
    MIRROR_SDMA_FAIL = -2, /* SDMA0 ring failed permanently */
    MIRROR_ERR = 0,        /* real VRAM alloc or SDMA upload error/timeout */
    MIRROR_OK = 1,         /* mirror ready and up to date */
    MIRROR_RETRY = 2,      /* benign race: window destroyed/resized while sleeping */
};

static void wm_gpu_defer_vram_free(u64 mc, u64 bytes)
{
    if (!mc || !bytes) {
        return;
    }

    if (s_gpu_free_cnt >= GPU_FREE_Q_CAP) {
        kprintf("wm: deferred VRAM free queue full (%u); retaining 0x%llx (%llu B)\n",
                GPU_FREE_Q_CAP, mc, bytes);
        return;
    }

    u32 slot = (s_gpu_free_head + s_gpu_free_cnt) % GPU_FREE_Q_CAP;
    s_gpu_free_q[slot].mc = mc;
    s_gpu_free_q[slot].bytes = bytes;
    s_gpu_free_cnt++;

    if (s_gpu_mode) {
        s_gpu_recheck = 1;
        sched_wake(&s_chan);
    }
}

static void wm_gpu_defer_surf_free(Surface s)
{
    if (!s.px) {
        return;
    }

    if (s_surf_free_cnt >= SURF_FREE_Q_CAP) {
        kprintf("wm: deferred surface free queue full (%u); retaining %dx%d surface\n",
                SURF_FREE_Q_CAP, s.w, s.h);
        return;
    }

    u32 slot = (s_surf_free_head + s_surf_free_cnt) % SURF_FREE_Q_CAP;
    s_surf_free_q[slot] = s;
    s_surf_free_cnt++;

    if (s_gpu_mode) {
        s_gpu_recheck = 1;
        sched_wake(&s_chan);
    }
}

static void wm_gpu_drain_surf_free_q(void)
{
    if (s_wm_upload_pending) {
        if (!gpudev_display()->wait_comp(0)) {
            return;
        }

        s_wm_upload_pending = 0;
        s_wm_uploading_win = NULL;
    }

    if (s_wm_uploading_win != NULL) {
        return;
    }

    while (s_surf_free_cnt > 0) {
        Surface s = s_surf_free_q[s_surf_free_head];
        s_surf_free_head = (s_surf_free_head + 1u) % SURF_FREE_Q_CAP;
        s_surf_free_cnt--;
        gfx_free(&s);
    }
}

static void wm_gpu_drain_vram_free_q(void)
{
    if (!s_gpu_free_cnt) {
        return;
    }

    /* Wait once for any in-flight compositor pass or timed-out upload before
       draining; if still busy, keep the queued mirrors intact for a later drain. */
    const GpuDisplayOps *disp = gpudev_display();
    if (!disp->wait_comp(500)) {
        return;
    }

    while (s_gpu_free_cnt > 0) {
        GpuFreeItem it = s_gpu_free_q[s_gpu_free_head];
        s_gpu_free_head = (s_gpu_free_head + 1u) % GPU_FREE_Q_CAP;
        s_gpu_free_cnt--;
        disp->win_free(it.mc, it.bytes);
    }
}

static void wm_gpu_drain_free_queues(void)
{
    wm_gpu_drain_surf_free_q();
    wm_gpu_drain_vram_free_q();
}

static void wm_gpu_poll_deferred_frees(void)
{
    if (!s_wm_upload_pending && !s_surf_free_cnt && !s_gpu_free_cnt) {
        return;
    }

    if (!gpudev_display()->wait_comp(0)) {
        return;
    }

    s_wm_upload_pending = 0;
    s_wm_uploading_win = NULL;
    wm_gpu_drain_surf_free_q();
    wm_gpu_drain_vram_free_q();
}

static int win_ensure_gpu_mirror(Window *w)
{
    if (!w || !w->used || !w->surf.px) {
        return MIRROR_RETRY;
    }

    const GpuDisplayOps *disp = gpudev_display();
    int idx = (int)(w - s_win);
    for (int tries = 0; tries < 2; tries++) {
        if (!w->used || !w->surf.px) {
            return MIRROR_RETRY;
        }

        u64 need = (u64)s_cap[idx].cap_w * (u64)s_cap[idx].cap_h * 4ull;
        if (!need) {
            need = (u64)w->surf.pitch * (u64)w->surf.h * 4ull;
        }

        if (!need) {
            return MIRROR_RETRY;
        }

        if (!w->gpu_mirror_mc) {
            u64 mc = disp->win_alloc(need);
            if (!mc) {
                return MIRROR_ERR;
            }

            /* S3: re-validate window state and capacity after sleeping inside win_alloc(). */
            if (!w->used || !w->surf.px) {
                wm_gpu_defer_vram_free(mc, need);
                return MIRROR_RETRY;
            }

            if (w->gpu_mirror_mc) {
                wm_gpu_defer_vram_free(mc, need);
                break;
            }

            u64 cur_need = (u64)s_cap[idx].cap_w * (u64)s_cap[idx].cap_h * 4ull;
            if (!cur_need) {
                cur_need = (u64)w->surf.pitch * (u64)w->surf.h * 4ull;
            }

            if (cur_need > need) {
                wm_gpu_defer_vram_free(mc, need);
                continue;
            }

            w->gpu_mirror_mc = mc;
            w->gpu_mirror_bytes = need;
            w->gpu_dirty_y0 = 0;
            w->gpu_dirty_y1 = w->surf.h;
        }

        break;
    }

    if (!w->used || !w->surf.px || !w->gpu_mirror_mc) {
        return MIRROR_RETRY;
    }

    if (w->gpu_dirty_y0 < w->gpu_dirty_y1) {
        /* M10: snapshot and clear dirty rows before sleeping in SDMA0 upload so concurrent
           wm_damage() calls during upload are preserved for the next frame. */
        i32 y0 = w->gpu_dirty_y0, y1 = w->gpu_dirty_y1;
        w->gpu_dirty_y0 = 0;
        w->gpu_dirty_y1 = 0;

        if (y0 < 0) {
            y0 = 0;
        }

        if (y1 > w->surf.h) {
            y1 = w->surf.h;
        }

        const u32 *px = w->surf.px;
        u32 pitch = (u32)w->surf.pitch;
        u64 mc = w->gpu_mirror_mc;

        if (y0 < y1 && pitch > 0) {
            if (s_wm_upload_pending) {
                wm_gpu_drain_surf_free_q();

                if (s_wm_upload_pending) {
                    win_mark_surf_dirty(w, y0, y1);
                    return MIRROR_ERR;
                }
            }

            u32 max_rows = (u32)((16ull << 20) / ((u64)pitch * 4ull));
            if (max_rows == 0) {
                max_rows = 1u;
            }

            i32 cur_y = y0;
            while (cur_y < y1) {
                i32 end_y = cur_y + (i32)max_rows;
                if (end_y > y1) {
                    end_y = y1;
                }

                /* S3: re-validate window, surface backing, and VRAM mirror before each strip. */
                if (!w->used || w->surf.px != px || w->gpu_mirror_mc != mc ||
                    (u64)end_y * (u64)pitch * 4ull > w->gpu_mirror_bytes) {
                    return MIRROR_RETRY;
                }

                s_wm_uploading_win = w;

                int step_rc = disp->win_upload(mc, px, pitch, (u32)cur_y, (u32)end_y);
                if (step_rc > 0) {
                    s_wm_uploading_win = NULL;
                    wm_gpu_drain_surf_free_q();
                    cur_y = end_y;
                    continue;
                }

                if (step_rc == 0 || !disp->wait_comp(0)) {
                    /* WM-3: SDMA copy timed out while still queued; keep s_wm_uploading_win
                       set so host surface and mirror VRAM frees stay deferred until complete. */
                    s_wm_upload_pending = 1;
                } else {
                    s_wm_uploading_win = NULL;
                    wm_gpu_drain_surf_free_q();
                }

                if (w->used && w->surf.px == px && w->gpu_mirror_mc == mc) {
                    win_mark_surf_dirty(w, cur_y, y1);
                }

                return step_rc < 0 ? MIRROR_SDMA_FAIL : MIRROR_ERR;
            }
        }
    }

    return MIRROR_OK;
}

static void gpu_emit_blit(u64 src_mc, u32 src_pitch, Rect r, i32 sx, i32 sy, u32 flags)
{
    if (rect_empty(r) || !src_mc) {
        return;
    }

    if (s_gpu_nops >= GPU_MAX_OPS) {
        s_gpu_ops_overflow = 1;
        return;
    }

    GpuCompOp *op = &s_gpu_ops[s_gpu_nops++];
    memset(op, 0, sizeof *op);
    op->kind = WM_COMP_BLIT;
    op->flags = flags;
    op->src_mc = src_mc;
    op->dx = r.x0;
    op->dy = r.y0;
    op->w = r.x1 - r.x0;
    op->h = r.y1 - r.y0;
    op->sx = sx;
    op->sy = sy;
    op->src_pitch = src_pitch;
}

static void gpu_emit_alpha(u64 src_mc, u32 src_pitch, Rect r, i32 sx, i32 sy, u32 mode, u32 wa,
                           u32 ck)
{
    if (rect_empty(r) || !src_mc) {
        return;
    }

    if (s_gpu_nops >= GPU_MAX_OPS) {
        s_gpu_ops_overflow = 1;
        return;
    }

    GpuCompOp *op = &s_gpu_ops[s_gpu_nops++];
    memset(op, 0, sizeof *op);
    op->kind = WM_COMP_ALPHA;
    op->flags = mode;
    op->src_mc = src_mc;
    op->dx = r.x0;
    op->dy = r.y0;
    op->w = r.x1 - r.x0;
    op->h = r.y1 - r.y0;
    op->sx = sx;
    op->sy = sy;
    op->src_pitch = src_pitch;
    op->u0 = wa;
    op->u1 = ck;
}

static void gpu_emit_rounded(const Window *w, u64 src_mc, u32 src_pitch, Rect r, i32 src_sx,
                             i32 src_sy, u32 border_rgb, u32 galpha, u32 flags)
{
    if (rect_empty(r) || !src_mc) {
        return;
    }

    if (s_gpu_nops >= GPU_MAX_OPS) {
        s_gpu_ops_overflow = 1;
        return;
    }

    GpuCompOp *op = &s_gpu_ops[s_gpu_nops++];
    memset(op, 0, sizeof *op);
    op->kind = WM_COMP_ROUNDED;
    op->flags = flags;
    op->src_mc = src_mc;
    op->dx = r.x0;
    op->dy = r.y0;
    op->w = r.x1 - r.x0;
    op->h = r.y1 - r.y0;
    op->sx = r.x0 - w->r.x0;
    op->sy = r.y0 - w->r.y0;
    op->src_pitch = src_pitch;
    op->p0 = w->r.x1 - w->r.x0;
    op->p1 = w->r.y1 - w->r.y0;
    op->p2 = src_sx;
    op->p3 = src_sy;
    op->u0 = (border_rgb & 0xFFFFFFu) | ((galpha & 0xFFu) << 24);
}

static void gpu_draw_shadow(const Window *w, Rect clip)
{
    Rect sh = rect_move(w->r, 0, SHADOW_DY);

    Rect a = rect_and(rect_grow(sh, SHADOW), clip);
    if (rect_empty(a)) {
        return;
    }

    if (s_gpu_nops >= GPU_MAX_OPS) {
        s_gpu_ops_overflow = 1;
        return;
    }

    GpuCompOp *op = &s_gpu_ops[s_gpu_nops++];
    memset(op, 0, sizeof *op);
    op->kind = WM_COMP_SHADOW;
    op->flags = (w == s_focus || (w->flags & WF_POPUP)) ? 1u : 0u;
    op->dx = a.x0;
    op->dy = a.y0;
    op->w = a.x1 - a.x0;
    op->h = a.y1 - a.y0;
    op->p0 = sh.x0 + RADIUS;
    op->p1 = sh.x1 - RADIUS;
    op->p2 = sh.y0 + RADIUS;
    op->p3 = sh.y1 - RADIUS;
    op->p4 = w->r.y0;
    op->p5 = w->r.y1;
}

static void gpu_emit_opaque_or_glass(const Window *w, Rect a, int glass, u32 galpha)
{
    if (rect_empty(a)) {
        return;
    }

    if (!glass && w->gpu_surf.active) {
        const WinGpuFrame *cf = &w->gpu_surf.cur;
        Rect c = wm_client_rect(w);
        i32 gx0 = c.x0 + cf->ox, gy0 = c.y0 + cf->oy;
        Rect gs = rect_and(c, rect_wh(gx0, gy0, cf->w, cf->h));

        Rect hit = rect_and(a, gs);
        if (!rect_empty(hit)) {
            Rect around[4] = {
                {a.x0, a.y0, a.x1, hit.y0},
                {a.x0, hit.y1, a.x1, a.y1},
                {a.x0, hit.y0, hit.x0, hit.y1},
                {hit.x1, hit.y0, a.x1, hit.y1},
            };
            for (int i = 0; i < 4; i++) {
                if (!rect_empty(around[i])) {
                    gpu_emit_blit(w->gpu_mirror_mc, (u32)w->surf.pitch, around[i],
                                  around[i].x0 - w->r.x0, around[i].y0 - w->r.y0, 0u);
                }
            }
            gpu_emit_blit(cf->vram_mc, cf->pitch_px, hit, hit.x0 - gx0, hit.y0 - gy0,
                          cf->swap_rb ? 1u : 0u);
            return;
        }
    }

    if (!glass) {
        gpu_emit_blit(w->gpu_mirror_mc, (u32)w->surf.pitch, a, a.x0 - w->r.x0, a.y0 - w->r.y0, 0u);
    } else {
        gpu_emit_alpha(w->gpu_mirror_mc, (u32)w->surf.pitch, a, a.x0 - w->r.x0, a.y0 - w->r.y0, 0u,
                       galpha, 0u);
    }
}

static void gpu_emit_rounded_strip(const Window *w, Rect strip, int glass, u32 border, u32 galpha)
{
    if (rect_empty(strip)) {
        return;
    }

    if (!glass && w->gpu_surf.active) {
        const WinGpuFrame *cf = &w->gpu_surf.cur;
        Rect c = wm_client_rect(w);
        i32 gx0 = c.x0 + cf->ox, gy0 = c.y0 + cf->oy;
        Rect gs = rect_and(c, rect_wh(gx0, gy0, cf->w, cf->h));

        Rect hit = rect_and(strip, gs);
        if (!rect_empty(hit)) {
            Rect around[4] = {
                {strip.x0, strip.y0, strip.x1, hit.y0},
                {strip.x0, hit.y1, strip.x1, strip.y1},
                {strip.x0, hit.y0, hit.x0, hit.y1},
                {hit.x1, hit.y0, strip.x1, hit.y1},
            };
            for (int i = 0; i < 4; i++) {
                if (!rect_empty(around[i])) {
                    gpu_emit_rounded(w, w->gpu_mirror_mc, (u32)w->surf.pitch, around[i],
                                     around[i].x0 - w->r.x0, around[i].y0 - w->r.y0, border, galpha,
                                     0u);
                }
            }
            gpu_emit_rounded(w, cf->vram_mc, cf->pitch_px, hit, hit.x0 - gx0, hit.y0 - gy0, border,
                             galpha, cf->swap_rb ? 1u : 0u);
            return;
        }
    }

    gpu_emit_rounded(w, w->gpu_mirror_mc, (u32)w->surf.pitch, strip, strip.x0 - w->r.x0,
                     strip.y0 - w->r.y0, border, galpha, 0u);
}

static void gpu_draw_body(const Window *w, Rect clip)
{
    if (w->alpha == 0) {
        return;
    }

    Rect a = rect_and(w->r, clip);
    if (rect_empty(a)) {
        return;
    }

    if (w->gpu_surf.active && w->gpu_surf.cur.premul_alpha) {
        const WinGpuFrame *cf = &w->gpu_surf.cur;
        Rect c = wm_client_rect(w);
        i32 gx0 = c.x0 + cf->ox, gy0 = c.y0 + cf->oy;
        Rect gs = rect_and(c, rect_wh(gx0, gy0, cf->w, cf->h));

        Rect hit = rect_and(a, gs);
        if (!rect_empty(hit)) {
            gpu_emit_alpha(cf->vram_mc, cf->pitch_px, hit, hit.x0 - gx0, hit.y0 - gy0, 1u, w->alpha,
                           0u);
        }

        return;
    }

    if (w->flags & WF_ALPHA) {
        gpu_emit_alpha(w->gpu_mirror_mc, (u32)w->surf.pitch, a, a.x0 - w->r.x0, a.y0 - w->r.y0, 1u,
                       w->alpha, 0u);
        return;
    }

    if (w->alpha < 255u || w->has_colorkey) {
        u32 mode = w->has_colorkey ? 2u : 0u;
        gpu_emit_alpha(w->gpu_mirror_mc, (u32)w->surf.pitch, a, a.x0 - w->r.x0, a.y0 - w->r.y0,
                       mode, w->alpha, w->colorkey & 0xFFFFFFu);
        return;
    }

    int glass = (w->flags & WF_GLASS) != 0;
    u32 galpha = (w->flags & WF_POPUP) ? 232u : 216u;

    i32 win_w = w->r.x1 - w->r.x0, win_h = w->r.y1 - w->r.y0;
    if (!shaped(w) || win_w < 2 * RADIUS || win_h < 2 * RADIUS) {
        gpu_emit_opaque_or_glass(w, a, glass, galpha);
        return;
    }

    u32 border = window_border_color(w);
    u32 ga = glass ? galpha : 255u;
    Rect top = rect_and(a, rect(w->r.x0, w->r.y0, w->r.x1, w->r.y0 + RADIUS));
    Rect mid = rect_and(a, rect(w->r.x0, w->r.y0 + RADIUS, w->r.x1, w->r.y1 - RADIUS));
    Rect bot = rect_and(a, rect(w->r.x0, w->r.y1 - RADIUS, w->r.x1, w->r.y1));
    gpu_emit_rounded_strip(w, top, glass, border, ga);
    gpu_emit_opaque_or_glass(w, mid, glass, galpha);
    gpu_emit_rounded_strip(w, bot, glass, border, ga);
}

static void gpu_draw_window(const Window *w, Rect clip)
{
    if (w->alpha == 0) {
        return;
    }

    if (shaped(w) && w->alpha == 255 && !w->has_colorkey) {
        gpu_draw_shadow(w, clip);
    }

    gpu_draw_body(w, clip);
}

static void gpu_paint(Rect r, int k)
{
    for (; k >= 0; k--) {
        if (shown(s_z[k]) && !rect_empty(rect_and(extent(s_z[k]), r))) {
            break;
        }
    }

    if (k < 0) {
        const Surface *wp = desktop_wallpaper();
        gpu_emit_blit(gpudev_display()->wallpaper_mc(), (u32)wp->pitch, r, r.x0, r.y0, 0u);
        return;
    }

    const Window *w = s_z[k];

    Rect core = rect_and(opaque_core(w), r);
    if (rect_empty(core)) {
        gpu_paint(r, k - 1);
        gpu_draw_window(w, r);
        return;
    }

    Rect part[4] = {
        {r.x0, r.y0, r.x1, core.y0},
        {r.x0, core.y1, r.x1, r.y1},
        {r.x0, core.y0, core.x0, core.y1},
        {core.x1, core.y0, r.x1, core.y1},
    };
    for (int i = 0; i < 4; i++) {
        if (rect_empty(part[i])) {
            continue;
        }

        gpu_paint(part[i], k - 1);
        gpu_draw_window(w, part[i]);
    }
    gpu_draw_body(w, core);
}

/* Linear bottom-to-top painter's-algorithm fallback when recursive occlusion
   splitting exceeds GPU_MAX_OPS: bounded to O(MAX_WIN) ops without disabling GPU mode. */
static void gpu_paint_flat(Rect r, int with_shadow)
{
    if (rect_empty(r)) {
        return;
    }

    const Surface *wp = desktop_wallpaper();
    gpu_emit_blit(gpudev_display()->wallpaper_mc(), (u32)wp->pitch, r, r.x0, r.y0, 0u);
    for (int k = 0; k < s_nz; k++) {
        const Window *w = s_z[k];
        if (!shown(w)) {
            continue;
        }

        if (rect_empty(rect_and(with_shadow ? extent(w) : w->r, r))) {
            continue;
        }

        if (with_shadow) {
            gpu_draw_window(w, r);
        } else {
            gpu_draw_body(w, r);
        }
    }
}

static void work_add_disjoint(Rect *work, int *nw, int cap, Rect r)
{
    r = rect_and(r, rect(0, 0, g_scr_w, g_scr_h));
    if (rect_empty(r)) {
        return;
    }

    for (int i = 0; i < *nw; i++) {
        Rect u = rect_or(work[i], r);
        if (!rect_empty(rect_and(work[i], r)) || area(u) * 4 <= (area(work[i]) + area(r)) * 5) {
            work[i] = work[--(*nw)];
            r = u;
            i = -1;
        }
    }

    if (*nw >= cap) {
        work[0] = rect_or(work[0], r);
        /* Re-merge work[0] with any rect it now overlaps. */
        Rect m = work[0];
        work[0] = work[--(*nw)];
        work_add_disjoint(work, nw, cap, m);
        return;
    }

    work[(*nw)++] = r;
}

static void wm_gpu_clear_surf(WinGpuSurf *g)
{
    g->active = 0;
    g->has_pend = 0;
    g->has_next = 0;
    memset(&g->cur, 0, sizeof g->cur);
    memset(&g->pend, 0, sizeof g->pend);
    memset(&g->next, 0, sizeof g->next);
}

static void wm_gpu_promote_frame(Window *w, const WinGpuFrame *f)
{
    WinGpuSurf *g = &w->gpu_surf;
    int alpha_changed = (!g->active) || (g->cur.premul_alpha != f->premul_alpha);
    g->cur = *f;
    g->cur.gfx_fence = 0;
    g->active = 1;
    gpudev_display()->bump_geom_gen();

    if (g->cur.premul_alpha && w->alpha == 0) {
        w->alpha = 255u;
    }

    if (shown(w)) {
        if (alpha_changed) {
            add_dirty(extent(w));
        } else {
            Rect c = wm_client_rect(w);

            Rect dmg = rect_and(c, rect_wh(c.x0 + g->cur.ox, c.y0 + g->cur.oy, g->cur.w, g->cur.h));
            if (!rect_empty(dmg)) {
                add_dirty(dmg);
            }
        }
    }
}

static void wm_gpu_detach_window(Window *w, const char *reason, u64 fence)
{
    WinGpuSurf *g = &w->gpu_surf;
    int had = g->active || g->has_pend || g->has_next;

    if (reason) {
        kprintf("wm: GPU window \"%s\" GFX fence %s (fence=0x%llx); detaching window\n", w->title,
                reason, fence);
    }

    wm_gpu_clear_surf(g);

    if (had) {
        gpudev_display()->bump_geom_gen();

        if (shown(w)) {
            add_dirty(extent(w));
        }

        sched_wake(&s_gpu_present_chan);
    }
}

static int wm_gpu_frame_matches(const WinGpuFrame *f, void *ctx, u64 vram_off, u64 size)
{
    if (f->ctx != ctx) {
        return 0;
    }

    return (size == ~0ull) || (f->vram_off >= vram_off && f->vram_off < vram_off + size);
}

static void wm_gpu_fallback(const char *why)
{
    kprintf("wm: GPU compositor fallback (%s)\n", why ? why : "unknown");
    const GpuDisplayOps *disp = gpudev_display();
    int back_locked = wm_modeset_lock_back();
    s_gpu_mode = 0;
    s_gpu_nprev = 0;
    s_gpu_recheck = 0;
    s_gpu_mirror_fail_streak = 0;
    wm_clear_display_confirm();
    disp->restore_gop_sync();
    for (int i = 0; i < MAX_WIN; i++) {
        if (s_win[i].used) {
            win_gpu_mirror_free(&s_win[i]);
            wm_gpu_clear_surf(&s_win[i].gpu_surf);
        }
    }
    /* Safe drain: amdgpu_disp_win_free() refuses to free VRAM if MEC0 is still busy/hung. */
    wm_gpu_drain_free_queues();

    int dma_in_flight = !back_locked || (disp->readback_pending && disp->readback_pending());

    /* Reset desktop size and s_back to UEFI GOP dimensions/pitch when leaving a switched
     * hardware mode (e.g. 4K or 720p), while preserving centered scaled modes (e.g. 1600x900
     * inside 1080p) whose pitch and allocated height already match UEFI GOP. */
    if (s_fb.px && s_fb.w > 0 && s_fb.h > 0 &&
        (g_scr_w > s_fb.w || g_scr_h > s_fb.h || s_back.pitch != s_fb.pitch ||
         s_back_alloc_h < s_fb.h)) {
        i32 target_w = s_fb.w;
        i32 target_h = s_fb.h;
        Surface new_back;
        memset(&new_back, 0, sizeof new_back);

        if (gfx_alloc_pitch(&new_back, target_w, target_h, s_fb.pitch)) {
            if (!dma_in_flight) {
                wm_free_back_surface_locked(&s_back);
            } else {
                static int s_back_quarantine_logged;

                if (!s_back_quarantine_logged) {
                    s_back_quarantine_logged = 1;
                    kprintf("wm: GPU readback DMA still active on fallback; keeping old back "
                            "buffer allocated\n");
                }
            }

            s_back = new_back;
            s_back_alloc_h = new_back.h;

            if (g_scr_w != target_w || g_scr_h != target_h) {
                g_scr_w = target_w;
                g_scr_h = target_h;
                s_has_clip = 0;
                desktop_on_resize(target_w, target_h);
                wm_refit_windows_to_screen((u32)target_w, (u32)target_h);
                clamp_cursor();
                win32_broadcast_display_change((u32)target_w, (u32)target_h);
            }
        } else if (g_scr_w > s_fb.w || g_scr_h > s_fb.h || g_scr_w > s_back.pitch ||
                   g_scr_h > s_back_alloc_h) {
            /* OOM fallback: clamp desktop strictly within both UEFI framebuffer and existing
             * s_back capacity so CPU paint() can never write past s_back.px. */
            i32 clamp_w = (g_scr_w > s_fb.w) ? s_fb.w : g_scr_w;
            i32 clamp_h = (g_scr_h > s_fb.h) ? s_fb.h : g_scr_h;

            if (clamp_w > s_back.pitch) {
                clamp_w = s_back.pitch;
            }

            if (clamp_h > s_back_alloc_h) {
                clamp_h = s_back_alloc_h;
            }

            s_back.w = clamp_w;
            s_back.h = clamp_h;
            g_scr_w = clamp_w;
            g_scr_h = clamp_h;
            s_has_clip = 0;
            desktop_on_resize(clamp_w, clamp_h);
            wm_refit_windows_to_screen((u32)clamp_w, (u32)clamp_h);
            clamp_cursor();
            win32_broadcast_display_change((u32)clamp_w, (u32)clamp_h);
        }
    }

    /* DISPLAY-12: restore CPU centering offsets (and black borders) when leaving GPU mode at a
     * reduced res. */
    if (s_fb.px && s_fb.w > 0 && s_fb.h > 0 && (g_scr_w < s_fb.w || g_scr_h < s_fb.h)) {
        u64 fb_px = (u64)s_fb.pitch * (u64)s_fb.h;
        memset(s_fb.px, 0, fb_px * 4ull);
        s_fb_ox = (s_fb.w - g_scr_w) / 2;
        s_fb_oy = (s_fb.h - g_scr_h) / 2;
    } else {
        s_fb_ox = 0;
        s_fb_oy = 0;
    }

    if (back_locked) {
        wm_modeset_unlock_back();
    }

    s_nstale = 0;
    s_cur_drawn.r = rect(0, 0, 0, 0);
    sched_wake(&s_gpu_present_chan);
    add_dirty(rect(0, 0, g_scr_w, g_scr_h));
}

static void wm_gpu_try_init(void)
{
    if (s_gpu_mode || s_gpu_user_off) {
        return;
    }

    if (!fs_mounted()) {
        return;
    }

    s_gpu_tried = 1;
    back_repair(rect(0, 0, g_scr_w, g_scr_h));
    const Surface *wp = desktop_wallpaper();
    /* DISPLAY-12: always pass native GOP dimensions to amdgpu_disp_init so dcn3_probe_active_pipe
       matches the restored UEFI viewport even when re-enabling GPU mode at a reduced resolution. */
    u32 nat_w = s_fb.w > 0 ? (u32)s_fb.w : (u32)g_boot.fb_width;
    u32 nat_h = s_fb.h > 0 ? (u32)s_fb.h : (u32)g_boot.fb_height;
    int wp_is_native = (wp && wp->px && (u32)wp->w >= nat_w && (u32)wp->h >= nat_h);
    GpuDispLuts luts;
    luts.shadow_hi = s_shadow_hi;
    luts.shadow_lo = s_shadow_lo;
    luts.corner = s_corner;
    luts.ring = s_ring;
    luts.cursor = &s_cursor[0][0];
    luts.wallpaper = wp_is_native ? wp->px : s_back.px;
    luts.wp_pitch = wp_is_native ? (u32)wp->pitch : (u32)s_back.pitch;

    const GpuDisplayOps *disp = gpudev_display();
    if (disp->init(s_back.px, nat_w, nat_h, (u32)s_back.pitch, &luts)) {
        if (((u32)g_scr_w != nat_w || (u32)g_scr_h != nat_h) &&
            !disp->set_viewport((u32)g_scr_w, (u32)g_scr_h, wp ? wp->px : NULL,
                                wp ? (u32)wp->pitch : 0u)) {
            wm_gpu_fallback("set_viewport");
            return;
        }

        s_fb_ox = 0;
        s_fb_oy = 0;
        s_gpu_mode = 1;
        s_gpu_nprev = 0;
        s_gpu_recheck = 0;
        s_gpu_mirror_fail_streak = 0;
        s_cur_prev_drawn = s_cur_drawn;
        for (int i = 0; i < MAX_WIN; i++) {
            if (s_win[i].used) {
                win_mark_surf_dirty(&s_win[i], 0, s_win[i].surf.h);
            }
        }
        add_dirty(rect(0, 0, g_scr_w, g_scr_h));
    }
}

static void wm_gpu_apply_req(void)
{
    int req = s_gpu_req;
    if (!req) {
        return;
    }

    s_gpu_req = 0;

    if (req < 0) {
        s_gpu_user_off = 1;

        if (s_gpu_mode) {
            gpudev_display()->wait_flip(50);
            wm_gpu_fallback("user off");
        }
    } else if (req > 0) {
        s_gpu_user_off = 0;
        s_gpu_tried = 0;
        wm_gpu_try_init();
    }
}

static void frame_gpu(void)
{
    const GpuDisplayOps *disp = gpudev_display();
    int waited_flip = disp->flip_pending();

    if (!disp->wait_flip(50)) {
        wm_gpu_fallback("GPU flip timeout");
        return;
    }

    wm_gpu_apply_req();

    if (!s_gpu_mode) {
        return;
    }

    /* S2: drain deferred host-surface and VRAM frees safely on the WM thread. */
    wm_gpu_drain_free_queues();

    while (s_evt != s_evh) {
        InputEvent e = s_evq[s_evt++ % EVQ];
        if (e.type == EV_KEY) {
            on_key(&e);
        } else {
            on_mouse(&e);
        }
    }

    if (g_ticks >= desktop_next_wake()) {
        s_need_frame = 1;
    }

    /* S4: non-blocking GFX0 fence promotion with two pending slots (pend + next). */
    for (int i = 0; i < MAX_WIN; i++) {
        Window *w = &s_win[i];

        WinGpuSurf *g = &w->gpu_surf;
        if (!w->used || (!g->has_pend && !g->has_next)) {
            continue;
        }

        if (g->has_next) {
            int ndone = disp->gfx_fence_done(g->next.gfx_fence);
            if (ndone > 0) {
                WinGpuFrame f = g->next;
                g->has_pend = 0;
                g->has_next = 0;
                memset(&g->pend, 0, sizeof g->pend);
                memset(&g->next, 0, sizeof g->next);
                wm_gpu_promote_frame(w, &f);
                sched_wake(&s_gpu_present_chan);
                continue;
            }

            if (ndone < 0) {
                wm_gpu_detach_window(w, "failed", g->next.gfx_fence);
                continue;
            }
        }

        if (g->has_pend) {
            int done = disp->gfx_fence_done(g->pend.gfx_fence);
            if (done == 0 && waited_flip && s_ndirty == 0) {
                /* Just woke at VSync with nothing else dirty: catch a GFX frame
                   finishing within 400 us instead of sleeping a full 1 ms tick. */
                u64 pfence = g->pend.gfx_fence;
                waited_flip = 0;
                done = disp->gfx_fence_wait_us(pfence, 400u);

                if (!w->used || !g->has_pend || g->pend.gfx_fence != pfence) {
                    continue;
                }
            }

            if (done > 0) {
                WinGpuFrame f = g->pend;

                if (g->has_next) {
                    g->pend = g->next;
                    g->has_next = 0;
                    memset(&g->next, 0, sizeof g->next);
                    s_gpu_recheck = 1;
                } else {
                    g->has_pend = 0;
                    memset(&g->pend, 0, sizeof g->pend);
                }

                wm_gpu_promote_frame(w, &f);
                sched_wake(&s_gpu_present_chan);
            } else if (done < 0 || (g_ticks - g->pend.tick) * 1000ull / HZ > 2000ull) {
                wm_gpu_detach_window(w, done < 0 ? "failed" : "timeout", g->pend.gfx_fence);
            } else {
                /* Keep compositing the last completed active image and poll again next tick. */
                s_gpu_recheck = 1;
            }
        }
    }

    u64 t0 = time_us();
    for (int i = 0; i < MAX_WIN; i++) {
        if (s_win[i].used && s_win[i].has_pending) {
            s_win[i].has_pending = 0;
            apply_rect(&s_win[i], s_win[i].pending);
        }
    }
    desktop_frame();

    Rect list[MAX_DIRTY];

    int n = s_ndirty;
    if (n) {
        memcpy(list, s_dirty, (usize)n * sizeof list[0]);
    }

    s_ndirty = 0;
    s_need_frame = 0;

    Cur cur = cursor_now();

    int cur_moved = !cur_same(&cur, &s_cur_drawn);
    if (n == 0 && !cur_moved) {
        return;
    }

    /* Upload dirty rows of visible CPU/GDI windows to their VRAM mirrors.
       Iterate stable s_win[] slots since win_ensure_gpu_mirror() may sleep. */
    int mirror_fail = 0;
    for (int i = 0; i < MAX_WIN; i++) {
        Window *w = &s_win[i];
        if (!w->used || !shown(w)) {
            continue;
        }

        int mr = win_ensure_gpu_mirror(w);
        if (mr == MIRROR_SDMA_FAIL) {
            wm_gpu_fallback("SDMA0 failed");
            return;
        }

        if (mr == MIRROR_RETRY) {
            if (w->used && shown(w)) {
                add_dirty(w->r);
                s_gpu_recheck = 1;
            }

            continue;
        }

        if (mr == MIRROR_ERR) {
            mirror_fail = 1;

            if (w->used && shown(w)) {
                add_dirty(w->r);
                s_gpu_recheck = 1;
            }
        }
    }

    if (!s_gpu_mode) {
        return;
    }

    if (mirror_fail) {
        if (++s_gpu_mirror_fail_streak >= 5) {
            wm_gpu_fallback("persistent mirror alloc/upload failure");
            return;
        }
    } else {
        s_gpu_mirror_fail_streak = 0;
    }

    /* Build pairwise-disjoint screen dirty rects covering both this frame and previous frame
     * (double-buffered). */
    Rect work[MAX_DIRTY];
    int nw = 0;
    for (int i = 0; i < n; i++) {
        work_add_disjoint(work, &nw, MAX_DIRTY, list[i]);
    }
    for (int i = 0; i < s_gpu_nprev; i++) {
        work_add_disjoint(work, &nw, MAX_DIRTY, s_gpu_prev_dirty[i]);
    }

    if (cur_moved) {
        work_add_disjoint(work, &nw, MAX_DIRTY, s_cur_prev_drawn.r);
        work_add_disjoint(work, &nw, MAX_DIRTY, s_cur_drawn.r);
    } else if (!cur_same(&s_cur_prev_drawn, &s_cur_drawn)) {
        work_add_disjoint(work, &nw, MAX_DIRTY, s_cur_prev_drawn.r);
        work_add_disjoint(work, &nw, MAX_DIRTY, s_cur_drawn.r);
    }

    Rect cur_scr = rect_and(cur.r, rect(0, 0, g_scr_w, g_scr_h));
    int need_cursor = 0;

    if (!rect_empty(cur_scr)) {
        if (cur_moved || !cur_same(&s_cur_prev_drawn, &s_cur_drawn)) {
            need_cursor = 1;
        } else {
            for (int i = 0; i < nw; i++) {
                if (!rect_empty(rect_and(work[i], cur_scr))) {
                    need_cursor = 1;
                    break;
                }
            }
        }

        if (need_cursor) {
            work_add_disjoint(work, &nw, MAX_DIRTY, cur_scr);
        }
    }

    /* M1: snapshot geometry generation before building ops; retry up to 3 times if
       VRAM bindings changed while waiting on s_gpu_mtx inside amdgpu_disp_compose(). */
    u64 comp_gens[MAX_WIN];
    int compose_rc = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        u64 geom_gen = disp->geom_gen();
        for (int i = 0; i < MAX_WIN; i++) {
            comp_gens[i] =
                (s_win[i].used && s_win[i].gpu_surf.active) ? s_win[i].gpu_surf.cur.gen : 0;
        }

        s_gpu_nops = 0;
        s_gpu_ops_overflow = 0;
        for (int i = 0; i < nw; i++) {
            gpu_paint(work[i], s_nz - 1);
        }

        if (s_gpu_ops_overflow || (need_cursor && s_gpu_nops >= GPU_MAX_OPS)) {
            Rect bb = rect(0, 0, 0, 0);
            for (int i = 0; i < nw; i++) {
                bb = rect_or(bb, work[i]);
            }
            s_gpu_nops = 0;
            s_gpu_ops_overflow = 0;
            gpu_paint_flat(bb, 1);

            if (s_gpu_ops_overflow || (need_cursor && s_gpu_nops >= GPU_MAX_OPS)) {
                s_gpu_nops = 0;
                s_gpu_ops_overflow = 0;
                gpu_paint_flat(bb, 0);
            }
        }

        if (need_cursor) {
            if (s_gpu_nops < GPU_MAX_OPS) {
                GpuCompOp *op = &s_gpu_ops[s_gpu_nops++];
                memset(op, 0, sizeof *op);
                op->kind = WM_COMP_CURSOR;
                op->dx = cur_scr.x0;
                op->dy = cur_scr.y0;
                op->w = cur_scr.x1 - cur_scr.x0;
                op->h = cur_scr.y1 - cur_scr.y0;
                op->sx = cur_scr.x0 - cur.r.x0;
                op->sy = cur_scr.y0 - cur.r.y0;
                op->p0 = cur.shape;
            } else {
                s_gpu_ops_overflow = 1;
            }
        }

        if (s_gpu_ops_overflow) {
            kprintf("wm: GPU op list overflow (>= %d ops); falling back to CPU framebuffer\n",
                    GPU_MAX_OPS);
            wm_gpu_fallback("GPU op overflow");
            return;
        }

        compose_rc = disp->compose(s_gpu_ops, s_gpu_nops, geom_gen);
        if (compose_rc >= 0) {
            break;
        }
    }

    if (compose_rc < 0) {
        for (int i = 0; i < nw; i++) {
            add_dirty(work[i]);
        }
        s_gpu_recheck = 1;
        return;
    }

    if (compose_rc == 0) {
        wm_gpu_fallback("gpu_disp_compose");
        return;
    }

    int flip_rc = disp->flip();
    if (flip_rc == 0) {
        wm_gpu_fallback("gpu_disp_flip");
        return;
    }

    if (flip_rc < 0) {
        for (int i = 0; i < nw; i++) {
            add_dirty(work[i]);
        }
        s_gpu_recheck = 1;
        return;
    }

    int woke_any = 0;
    for (int i = 0; i < MAX_WIN; i++) {
        if (comp_gens[i] && s_win[i].used && s_win[i].gpu_surf.active) {
            if (comp_gens[i] > s_win[i].gpu_surf.composed_gen) {
                s_win[i].gpu_surf.composed_gen = comp_gens[i];
            }

            woke_any = 1;
        }
    }

    if (woke_any) {
        sched_wake(&s_gpu_present_chan);
    }

    if (n) {
        memcpy(s_gpu_prev_dirty, list, (usize)n * sizeof list[0]);
    }

    s_gpu_nprev = n;
    s_cur_prev_drawn = s_cur_drawn;
    s_cur_drawn = cur;

    u64 dt = time_us() - t0;
    s_us_last = dt;
    s_us_total += dt;

    if (dt > s_us_max) {
        s_us_max = dt;
    }

    s_frames++;
    s_perf_frames++;
    s_perf_us += dt;

    if (dt > s_perf_max) {
        s_perf_max = dt;
    }
}

int wm_gpu_present(Window *w, void *ctx, u64 vram_off, u64 vram_mc, i32 ox, i32 oy, i32 sw, i32 sh,
                   u32 pitch_px, int swap_rb, int premul_alpha, u64 gfx_fence, int vsync)
{
    if (!s_gpu_mode || !w || !w->used) {
        return 0;
    }

    int use_alpha = premul_alpha || (!(w->flags & WF_DECOR) && (w->flags & WF_NOLIST));
    WinGpuSurf *g = &w->gpu_surf;
    u64 gen = ++g->present_gen;
    WinGpuFrame f;
    memset(&f, 0, sizeof f);
    f.ctx = ctx;
    f.vram_off = vram_off;
    f.vram_mc = vram_mc;
    f.gfx_fence = gfx_fence;
    f.tick = g_ticks;
    f.gen = gen;
    f.ox = ox;
    f.oy = oy;
    f.w = sw;
    f.h = sh;
    f.pitch_px = pitch_px;
    f.swap_rb = swap_rb;
    f.premul_alpha = !!use_alpha;

    int done = gfx_fence ? gpudev_display()->gfx_fence_done(gfx_fence) : 1;
    if (done > 0) {
        g->has_pend = 0;
        g->has_next = 0;
        memset(&g->pend, 0, sizeof g->pend);
        memset(&g->next, 0, sizeof g->next);
        wm_gpu_promote_frame(w, &f);
        sched_wake(&s_gpu_present_chan);
    } else if (done < 0) {
        wm_gpu_detach_window(w, "failed", gfx_fence);
        return 0;
    } else {
        /* GFX0 still rendering: never clobber pend/pend.tick if already occupied. */
        if (!g->has_pend) {
            g->pend = f;
            g->has_pend = 1;
        } else {
            g->next = f;
            g->has_next = 1;
        }

        s_gpu_recheck = 1;
        sched_wake(&s_chan);
    }

    if (!shown(w)) {
        return 1;
    }

    if (vsync) {
        /* Allow 1 frame pipelined ahead of WM composition so CPU/GPU work overlaps
           the DCN3 VSync wait and absorbs frame-time bursts without breaking VSync
           or reusing a swapchain image before MEC0 has finished reading it. */
        u64 t0 = time_us();
        while (s_gpu_mode && w->used &&
               ((g->active && g->cur.ctx == ctx) || (g->has_pend && g->pend.ctx == ctx) ||
                (g->has_next && g->next.ctx == ctx)) &&
               g->composed_gen + 1ull < gen && !(g_proc && g_proc->killed)) {
            if (time_us() - t0 >= 50000ull) {
                break;
            }

            sched_sleep(&s_gpu_present_chan, 1);
        }
    }

    return 1;
}

int wm_gpu_detach(void *ctx, u64 vram_off, u64 size)
{
    int detached = 0;
    for (int i = 0; i < MAX_WIN; i++) {
        Window *w = &s_win[i];
        if (!w->used) {
            continue;
        }

        WinGpuSurf *g = &w->gpu_surf;
        int hit = 0;

        if (g->active && wm_gpu_frame_matches(&g->cur, ctx, vram_off, size)) {
            g->active = 0;
            memset(&g->cur, 0, sizeof g->cur);
            hit = 1;
        }

        if (g->has_next && wm_gpu_frame_matches(&g->next, ctx, vram_off, size)) {
            g->has_next = 0;
            memset(&g->next, 0, sizeof g->next);
            hit = 1;
        }

        if (g->has_pend && wm_gpu_frame_matches(&g->pend, ctx, vram_off, size)) {
            if (g->has_next) {
                g->pend = g->next;
                g->has_next = 0;
                memset(&g->next, 0, sizeof g->next);
            } else {
                g->has_pend = 0;
                memset(&g->pend, 0, sizeof g->pend);
            }

            hit = 1;
        }

        if (hit) {
            gpudev_display()->bump_geom_gen();

            if (shown(w)) {
                add_dirty(extent(w));
            }

            detached = 1;
        }
    }

    if (detached) {
        sched_wake(&s_gpu_present_chan);
    }

    return detached;
}

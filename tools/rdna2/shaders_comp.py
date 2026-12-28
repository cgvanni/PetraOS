"""Shaders: GPU desktop compositor (GFX10.3 Wave32, bit-exact with kernel/gui/wm.c)."""

from .asm import Asm, EXEC_LO, IMM, LIT, S, V, VCC_LO


def _emit_mask_x(a, s_w, s_tgid_x, v_lx, v_tmp, s_tmp, done_lbl):
    """v_lx = (tgid_x << 5) + v0; mask EXEC_LO to v_lx < s_w; branch if empty."""
    a.s_lshl_b32(s_tmp, s_tgid_x, IMM(5))
    a.v_add_nc_u32(v_lx, S(s_tmp), 0)
    a.v_mov_b32(v_tmp, S(s_w))
    a.v_cmp_lt_u32(V(v_lx), v_tmp)             # vcc = (v_lx < s_w)
    a.s_and_b32(EXEC_LO, EXEC_LO, VCC_LO)
    a.s_cbranch_execz(done_lbl)


def _emit_gfx_mix(a, v_out, v_a, v_b, v_t, vt0, vt1, vt2, vt3):
    """v_out = gfx_mix(v_a, v_b, v_t) matching kernel/gui/gui.h bit-for-bit.
    v_out must be distinct from v_a, v_b, v_t, vt0..vt3."""
    # vt0 = s = t + (t >> 7); vt1 = inv = 256 - s
    a.v_lshrrev_b32(vt0, IMM(7), v_t)
    a.v_add_nc_u32(vt0, V(v_t), vt0)
    a.v_sub_nc_u32(vt1, LIT, vt0, lit=256)

    # Blue: ((ab * s + bb * inv) >> 8)
    a.v_and_b32(vt2, LIT, v_a, lit=0xFF)
    a.v_and_b32(vt3, LIT, v_b, lit=0xFF)
    a.v_mul_u32_u24(vt2, V(vt2), vt0)
    a.v_mul_u32_u24(vt3, V(vt3), vt1)
    a.v_add_nc_u32(v_out, V(vt2), vt3)
    a.v_lshrrev_b32(v_out, IMM(8), v_out)

    # Green: (((ag * s + bg * inv) >> 8) << 8)
    a.v_lshrrev_b32(vt2, IMM(8), v_a)
    a.v_and_b32(vt2, LIT, vt2, lit=0xFF)
    a.v_lshrrev_b32(vt3, IMM(8), v_b)
    a.v_and_b32(vt3, LIT, vt3, lit=0xFF)
    a.v_mul_u32_u24(vt2, V(vt2), vt0)
    a.v_mul_u32_u24(vt3, V(vt3), vt1)
    a.v_add_nc_u32(vt2, V(vt2), vt3)
    a.v_and_b32(vt2, LIT, vt2, lit=0xFF00)
    a.v_or_b32(v_out, V(v_out), vt2)

    # Red: (((ar * s + br * inv) >> 8) << 16)
    a.v_lshrrev_b32(vt2, IMM(16), v_a)
    a.v_and_b32(vt2, LIT, vt2, lit=0xFF)
    a.v_lshrrev_b32(vt3, IMM(16), v_b)
    a.v_and_b32(vt3, LIT, vt3, lit=0xFF)
    a.v_mul_u32_u24(vt2, V(vt2), vt0)
    a.v_mul_u32_u24(vt3, V(vt3), vt1)
    a.v_add_nc_u32(vt2, V(vt2), vt3)
    a.v_lshrrev_b32(vt2, IMM(8), vt2)
    a.v_lshlrev_b32(vt2, IMM(16), vt2)
    a.v_or_b32(v_out, V(v_out), vt2)


def _emit_div255_round(a, v_ch, s_wa):
    """v_ch = (v_ch * s_wa + 127) / 255 exact for 0 <= v_ch, s_wa <= 255."""
    a.v_mul_u32_u24(v_ch, S(s_wa), v_ch)
    a.v_add_nc_u32(v_ch, LIT, v_ch, lit=127)
    a.v_mul_u32_u24(v_ch, LIT, v_ch, lit=257)
    a.v_add_nc_u32(v_ch, LIT, v_ch, lit=257)
    a.v_lshrrev_b32(v_ch, IMM(16), v_ch)


def build_wm_blit_rect(arch="gfx10"):
    """Opaque 2D rect blit with optional R/B swap.
    grid = (ceil(w/32), h, 1), local = (32, 1, 1).
    USER_SGPR = 8, TGID_X_EN = 1, TGID_Y_EN = 1:
      s[0:1] = dst_base (dst_mc + (dy0*dst_pitch + dx0)*4)
      s[2:3] = src_base (src_mc + (sy0*src_pitch + sx0)*4)
      s4     = dst_stride_bytes
      s5     = src_stride_bytes
      s6     = rect_w
      s7     = flags (bit 0: swap R and B channels)
      s8     = tgid_x
      s9     = tgid_y
    VGPRS=1 (v0..v5), SGPRS=1 (s0..s11)."""
    a = Asm(arch)
    _emit_mask_x(a, 6, 8, 1, 2, 10, "done")
    a.s_mul_i32(10, 9, 4)
    a.s_add_u32(0, 0, 10); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(10, 9, 5)
    a.s_add_u32(2, 2, 10); a.s_addc_u32(3, 3, IMM(0))
    a.v_lshlrev_b32(2, IMM(2), 1)              # v2 = lx * 4
    a.global_load_dword(3, 2, 2)               # v3 = src[lx]
    a.s_waitcnt(0)
    a.s_and_b32(10, 7, IMM(1))
    a.s_cbranch_scc0("store")
    # Swap R (bits 23:16) and B (bits 7:0), keep G (bits 15:8).
    a.v_and_b32(4, LIT, 3, lit=0xFF)
    a.v_lshlrev_b32(4, IMM(16), 4)
    a.v_lshrrev_b32(5, IMM(16), 3)
    a.v_and_b32(5, LIT, 5, lit=0xFF)
    a.v_and_b32(3, LIT, 3, lit=0xFF00)
    a.v_or_b32(3, V(3), 4)
    a.v_or_b32(3, V(3), 5)
    a.label("store")
    a.global_store_dword(2, 3, 0, glc=1)
    a.label("done")
    a.s_endpgm()
    return a.resolve()


def build_wm_shadow_rect(arch="gfx10"):
    """Drop shadow darken over clipped rect using u32[SH_K*SH_K] LUT (SH_K = 38).
    Matches wm.c:draw_shadow() bit-for-bit. Coordinates passed biased by +4096.
    grid = (ceil(w/32), h, 1), local = (32, 1, 1).
    USER_SGPR = 14, TGID_X_EN = 1, TGID_Y_EN = 1:
      s[0:1] = dst_base (dst_mc + (a.y0*dst_pitch + a.x0)*4)
      s[2:3] = lut_base (u32[38*38] shadow alpha 0..255)
      s4     = dst_stride_bytes
      s5     = rect_w
      s6     = a.x0 + 4096
      s7     = a.y0 + 4096
      s8     = cx0 + 4096   (sh.x0 + RADIUS + 4096)
      s9     = cx1 + 4096   (sh.x1 - RADIUS + 4096)
      s10    = cy0 + 4096   (sh.y0 + RADIUS + 4096)
      s11    = cy1 + 4096   (sh.y1 - RADIUS + 4096)
      s12    = w.y0 + 4096
      s13    = w.y1 + 4096
      s14    = tgid_x
      s15    = tgid_y
    VGPRS=2 (v0..v11), SGPRS=3 (s0..s21)."""
    a = Asm(arch)
    _emit_mask_x(a, 5, 14, 1, 2, 16, "done")
    a.s_mul_i32(16, 15, 4)
    a.s_add_u32(0, 0, 16); a.s_addc_u32(1, 1, IMM(0))

    # Scalar y = s7 + tgid_y -> compute dy (s17) and in_wy (s18: 1 if s12 <= y < s13)
    a.s_add_u32(16, 7, 15)                     # s16 = y
    a.s_mov_b32(17, IMM(0))                    # s17 = dy = 0
    a.s_cmp_lt_u32(16, 10)                     # y < cy0?
    a.s_cbranch_scc0("chk_cy1")
    a.s_sub_u32(17, 10, 16)                    # dy = cy0 - y
    a.s_branch("dy_done")
    a.label("chk_cy1")
    a.s_cmp_lt_u32(16, 11)                     # y < cy1?
    a.s_cbranch_scc1("dy_done")
    a.s_sub_u32(17, 16, 11)
    a.s_add_u32(17, 17, IMM(1))                # dy = y - cy1 + 1
    a.label("dy_done")
    # Clamp dy <= 37
    a.s_cmp_lt_u32(17, IMM(38))
    a.s_cbranch_scc1("dy_ok")
    a.s_mov_b32(17, IMM(37))
    a.label("dy_ok")
    # lut_row = lut_base + dy * 38 * 4
    a.s_mul_i32(19, 17, LIT, lit=38 * 4)
    a.s_add_u32(2, 2, 19); a.s_addc_u32(3, 3, IMM(0))

    # in_wy (s18) = (y >= w.y0 && y < w.y1)
    a.s_mov_b32(18, IMM(0))
    a.s_cmp_lt_u32(16, 12)                     # y < w.y0 -> not in_wy
    a.s_cbranch_scc1("wy_done")
    a.s_cmp_lt_u32(16, 13)                     # y < w.y1 -> in_wy = 1
    a.s_cbranch_scc0("wy_done")
    a.s_mov_b32(18, IMM(1))
    a.label("wy_done")

    # Per-lane x = s6 + v1
    a.v_add_nc_u32(2, S(6), 1)                 # v2 = x
    # Default middle: dx = 0, in_mid = 1
    a.v_mov_b32(3, IMM(0))                     # v3 = dx
    a.v_mov_b32(4, IMM(1))                     # v4 = in_mid

    # Left wing: if x < cx0: dx = cx0 - x, in_mid = 0
    a.v_mov_b32(5, S(8))                       # v5 = cx0
    a.v_cmp_lt_u32(V(2), 5)                    # vcc = (x < cx0)
    a.v_subrev_nc_u32(6, V(2), 5)              # v6 = cx0 - x
    a.v_cndmask_b32(3, V(3), 6)
    a.v_mov_b32(6, IMM(0))
    a.v_cndmask_b32(4, V(4), 6)

    # Right wing: if x >= cx1 (i.e. cx1 <= x, i.e. !(x < cx1)): dx = x - cx1 + 1, in_mid = 0
    a.v_mov_b32(5, S(9))                       # v5 = cx1
    a.v_cmp_lt_u32(V(2), 5)                    # vcc = (x < cx1) -> false means x >= cx1!
    a.v_sub_nc_u32(6, V(2), 5)                 # v6 = x - cx1
    a.v_add_nc_u32(6, IMM(1), 6)               # v6 = x - cx1 + 1
    # cndmask(d, src0, vsrc1): vcc=1 -> vsrc1, vcc=0 -> src0. So keep v3 when vcc=1, take v6 when vcc=0!
    a.v_cndmask_b32(3, V(6), 3)
    a.v_mov_b32(6, IMM(0))
    a.v_cndmask_b32(4, V(6), 4)

    # Clamp dx <= 37 and load alpha = lut_row[dx]
    a.v_min_u32(3, IMM(37), 3)
    a.v_lshlrev_b32(5, IMM(2), 3)              # v5 = dx * 4
    a.v_lshlrev_b32(6, IMM(2), 1)              # v6 = lx * 4
    a.global_load_dword(7, 5, 2)               # v7 = alpha
    a.global_load_dword(8, 6, 0)               # v8 = dst pixel
    a.s_waitcnt(0)

    # If in_mid && in_wy, force alpha = 0
    a.s_cmp_eq_u32(18, IMM(1))
    a.s_cbranch_scc0("apply")
    a.v_cmp_eq_u32(IMM(1), 4)                  # vcc = (in_mid == 1)
    a.v_mov_b32(5, IMM(0))
    a.v_cndmask_b32(7, V(7), 5)

    a.label("apply")
    # darken(p, a): inv = 256 - a; ch_out = (ch * inv) >> 8
    a.v_sub_nc_u32(5, LIT, 7, lit=256)         # v5 = inv
    # Blue
    a.v_and_b32(9, LIT, 8, lit=0xFF)
    a.v_mul_u32_u24(9, V(9), 5)
    a.v_lshrrev_b32(9, IMM(8), 9)
    # Green
    a.v_lshrrev_b32(10, IMM(8), 8)
    a.v_and_b32(10, LIT, 10, lit=0xFF)
    a.v_mul_u32_u24(10, V(10), 5)
    a.v_and_b32(10, LIT, 10, lit=0xFF00)
    a.v_or_b32(9, V(9), 10)
    # Red
    a.v_lshrrev_b32(10, IMM(16), 8)
    a.v_and_b32(10, LIT, 10, lit=0xFF)
    a.v_mul_u32_u24(10, V(10), 5)
    a.v_lshrrev_b32(10, IMM(8), 10)
    a.v_lshlrev_b32(10, IMM(16), 10)
    a.v_or_b32(9, V(9), 10)

    a.global_store_dword(6, 9, 0, glc=1)
    a.label("done")
    a.s_endpgm()
    return a.resolve()


def build_wm_rounded_edge(arch="gfx10"):
    """Top or bottom RADIUS=11 corner rows of a shaped window (+ border + optional glass + swap_rb).
    Matches wm.c:draw_body() lines 435-473 bit-for-bit.
    grid = (ceil(w/32), h, 1), local = (32, 1, 1).
    USER_SGPR = 14, TGID_X_EN = 1, TGID_Y_EN = 1:
      s[0:1] = dst_base (dst_mc + (a.y0*dst_pitch + a.x0)*4)
      s[2:3] = src_base (src_mc + ((a.y0 - w.y0)*src_pitch + (a.x0 - w.x0))*4)
      s[4:5] = lut_base (corner[121] u32 at +0, ring[121] u32 at +512 bytes)
      s6     = dst_stride_bytes
      s7     = src_stride_bytes | (swap_rb << 31)
      s8     = rect_w
      s9     = a.x0 - w.x0  (>= 0)
      s10    = a.y0 - w.y0  (>= 0)
      s11    = win_w
      s12    = win_h
      s13    = border_rgb | (galpha << 24)  (galpha=255 opaque, 216/232 glass)
      s14    = tgid_x
      s15    = tgid_y
    VGPRS=2 (v0..v17), SGPRS=3 (s0..s22)."""
    a = Asm(arch)
    _emit_mask_x(a, 8, 14, 1, 2, 16, "done")
    a.s_mul_i32(16, 15, 6)
    a.s_add_u32(0, 0, 16); a.s_addc_u32(1, 1, IMM(0))
    # Bit 31 of s7 = swap_rb (src_stride_bytes <= 16384 so high bits are free).
    a.s_lshr_b32(22, 7, IMM(31))               # s22 = swap_rb (0 or 1)
    a.s_and_b32(16, 7, LIT, lit=0x7FFFFFFF)    # s16 = src_stride_bytes
    a.s_mul_i32(16, 15, 16)
    a.s_add_u32(2, 2, 16); a.s_addc_u32(3, 3, IMM(0))

    # Scalar ly = s10 + tgid_y; j = (ly < 11) ? ly : (win_h - 1 - ly)
    a.s_add_u32(16, 10, 15)                    # s16 = ly
    a.s_cmp_lt_u32(16, IMM(11))
    a.s_cbranch_scc1("j_ok")
    a.s_sub_u32(17, 12, IMM(1))
    a.s_sub_u32(16, 17, 16)                    # j = win_h - 1 - ly
    a.label("j_ok")
    a.s_cmp_lt_u32(16, IMM(11))
    a.s_cbranch_scc1("j_clamped")
    a.s_mov_b32(16, IMM(10))
    a.label("j_clamped")
    a.s_mul_i32(17, 16, IMM(11 * 4))           # s17 = j * 11 * 4
    a.s_add_u32(4, 4, 17); a.s_addc_u32(5, 5, IMM(0))

    # Extract galpha (s18) and border_rgb (s19)
    a.s_lshr_b32(18, 13, IMM(24))
    a.s_and_b32(19, 13, LIT, lit=0xFFFFFF)

    # m1 = win_w - 11 (s20)
    a.s_sub_u32(20, 11, IMM(11))

    # Per-lane lx_win = s9 + v1
    a.v_add_nc_u32(2, S(9), 1)                 # v2 = lx_win
    # Default: middle span (in_corner = 0, col = 0)
    a.v_mov_b32(3, IMM(0))                     # v3 = col
    a.v_mov_b32(4, IMM(0))                     # v4 = in_corner

    # Left corner: lx_win < 11 -> col = lx_win, in_corner = 1
    a.v_mov_b32(5, IMM(11))
    a.v_cmp_lt_u32(V(2), 5)                    # vcc = (lx_win < 11)
    a.v_cndmask_b32(3, V(3), 2)
    a.v_mov_b32(6, IMM(1))
    a.v_cndmask_b32(4, V(4), 6)

    # Right corner: lx_win >= win_w - 11 (i.e. !(lx_win < m1)) -> col = win_w - 1 - lx_win, in_corner = 1
    a.v_mov_b32(5, S(20))                      # v5 = m1
    a.v_cmp_lt_u32(V(2), 5)                    # vcc = (lx_win < m1); false -> right corner!
    a.s_sub_u32(21, 11, IMM(1))                # s21 = win_w - 1
    a.v_sub_nc_u32(6, S(21), 2)                # v6 = win_w - 1 - lx_win
    a.v_cndmask_b32(3, V(6), 3)                # vcc=0 -> v6, vcc=1 -> v3
    a.v_mov_b32(6, IMM(1))
    a.v_cndmask_b32(4, V(6), 4)

    a.v_min_u32(3, IMM(10), 3)
    a.v_lshlrev_b32(5, IMM(2), 3)              # v5 = col * 4
    a.v_lshlrev_b32(6, IMM(2), 1)              # v6 = lx * 4

    # Load src, dst, corner_cov, ring_cov
    a.global_load_dword(7, 6, 2)               # v7 = sp
    a.global_load_dword(8, 6, 0)               # v8 = dp
    a.global_load_dword(9, 5, 4, off=0)        # v9 = corner_cov
    a.global_load_dword(10, 5, 4, off=512)     # v10 = ring_cov
    a.s_waitcnt(0)

    # Optional R/B channel swap for RGBA Vulkan swapchains (bit 31 of s7).
    a.s_and_b32(16, 22, IMM(1))
    a.s_cbranch_scc0("no_swap_rb")
    a.v_and_b32(11, LIT, 7, lit=0xFF)
    a.v_lshlrev_b32(11, IMM(16), 11)
    a.v_lshrrev_b32(12, IMM(16), 7)
    a.v_and_b32(12, LIT, 12, lit=0xFF)
    a.v_and_b32(7, LIT, 7, lit=0xFF00)
    a.v_or_b32(7, V(7), 11)
    a.v_or_b32(7, V(7), 12)
    a.label("no_swap_rb")

    # For middle lanes (in_corner == 0): corner_cov = 255, ring_cov = 0
    a.v_cmp_eq_u32(IMM(1), 4)                  # vcc = (in_corner == 1)
    a.v_cndmask_b32(9, LIT, 9, lit=255)        # vcc=0 -> 255, vcc=1 -> v9
    a.v_cndmask_b32(10, IMM(0), 10)            # vcc=0 -> 0,   vcc=1 -> v10

    # body = (galpha < 255) ? gfx_mix(sp, dp, galpha) : sp
    a.v_mov_b32(11, V(7))                      # v11 = body
    a.s_cmp_lt_u32(18, LIT, lit=255)
    a.s_cbranch_scc0("no_glass")
    a.v_mov_b32(12, S(18))                     # v12 = galpha
    _emit_gfx_mix(a, 11, 7, 8, 12, 13, 14, 15, 16)
    a.label("no_glass")

    # blended_ring = gfx_mix(border, body, ring_cov)
    a.v_mov_b32(12, S(19))                     # v12 = border_rgb
    _emit_gfx_mix(a, 17, 12, 11, 10, 13, 14, 15, 16)

    # out = gfx_mix(blended_ring, dp, corner_cov)
    # Note: corner_cov==0 -> gfx_mix(x, dp, 0) == dp & 0xFFFFFF (exact match to wm.c!)
    _emit_gfx_mix(a, 11, 17, 8, 9, 13, 14, 15, 16)

    a.global_store_dword(6, 11, 0, glc=1)
    a.label("done")
    a.s_endpgm()
    return a.resolve()


def build_wm_alpha_rect(arch="gfx10"):
    """Translucent / glass / premultiplied ARGB (WF_ALPHA) / colorkey window body.
    Matches wm.c:draw_body() lines 368-433 bit-for-bit.
    grid = (ceil(w/32), h, 1), local = (32, 1, 1).
    USER_SGPR = 10, TGID_X_EN = 1, TGID_Y_EN = 1:
      s[0:1] = dst_base
      s[2:3] = src_base
      s4     = dst_stride_bytes
      s5     = src_stride_bytes
      s6     = rect_w
      s7     = mode (0 = const alpha, 1 = WF_ALPHA premul ARGB, 2 = colorkey + const alpha)
      s8     = wa (0..255)
      s9     = colorkey (0x00RRGGBB, mode 2)
      s10    = tgid_x
      s11    = tgid_y
    VGPRS=3 (v0..v17), SGPRS=2 (s0..s13)."""
    a = Asm(arch)
    _emit_mask_x(a, 6, 10, 1, 2, 12, "done")
    a.s_mul_i32(12, 11, 4)
    a.s_add_u32(0, 0, 12); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(12, 11, 5)
    a.s_add_u32(2, 2, 12); a.s_addc_u32(3, 3, IMM(0))
    a.v_lshlrev_b32(2, IMM(2), 1)              # v2 = lx * 4
    a.global_load_dword(3, 2, 2)               # v3 = sp
    a.global_load_dword(4, 2, 0)               # v4 = dp
    a.s_waitcnt(0)

    a.s_cmp_eq_u32(7, IMM(1))
    a.s_cbranch_scc1("mode_premul")
    a.s_cmp_eq_u32(7, IMM(2))
    a.s_cbranch_scc1("mode_colorkey")

    # --- Mode 0: constant alpha (WF_GLASS or w->alpha < 255) ---
    a.v_mov_b32(5, S(8))
    _emit_gfx_mix(a, 6, 3, 4, 5, 7, 8, 9, 10)
    a.global_store_dword(2, 6, 0, glc=1)
    a.s_branch("done")

    # --- Mode 2: colorkey + optional const alpha ---
    a.label("mode_colorkey")
    a.v_and_b32(5, LIT, 3, lit=0xFFFFFF)       # v5 = sp & 0xFFFFFF
    a.v_mov_b32(6, V(5))                       # v6 = blended (if wa==255, just sp)
    a.s_cmp_lt_u32(8, LIT, lit=255)
    a.s_cbranch_scc0("ck_cmp")
    a.v_mov_b32(7, S(8))
    _emit_gfx_mix(a, 6, 5, 4, 7, 8, 9, 10, 11)
    a.label("ck_cmp")
    a.v_cmp_eq_u32(S(9), 5)                    # vcc = (sp_rgb == colorkey)
    a.v_cndmask_b32(6, V(6), 4)                # keep dp when matched
    a.global_store_dword(2, 6, 0, glc=1)
    a.s_branch("done")

    # --- Mode 1: WF_ALPHA premultiplied 0xAARRGGBB + optional wa ---
    a.label("mode_premul")
    a.v_lshrrev_b32(5, IMM(24), 3)             # v5 = sa
    a.v_lshrrev_b32(6, IMM(16), 3)
    a.v_and_b32(6, LIT, 6, lit=0xFF)           # v6 = sr
    a.v_lshrrev_b32(7, IMM(8), 3)
    a.v_and_b32(7, LIT, 7, lit=0xFF)           # v7 = sg
    a.v_and_b32(8, LIT, 3, lit=0xFF)           # v8 = sb

    a.s_cmp_lt_u32(8, LIT, lit=255)
    a.s_cbranch_scc0("pm_blend")
    _emit_div255_round(a, 5, 8)
    _emit_div255_round(a, 6, 8)
    _emit_div255_round(a, 7, 8)
    _emit_div255_round(a, 8, 8)

    a.label("pm_blend")
    # inv = 256 - (sa + (sa >> 7))
    a.v_lshrrev_b32(9, IMM(7), 5)
    a.v_add_nc_u32(9, V(5), 9)
    a.v_sub_nc_u32(9, LIT, 9, lit=256)         # v9 = inv

    # r = min(255, sr + ((dr * inv + 128) >> 8))
    a.v_lshrrev_b32(10, IMM(16), 4)
    a.v_and_b32(10, LIT, 10, lit=0xFF)
    a.v_mul_u32_u24(10, V(10), 9)
    a.v_add_nc_u32(10, LIT, 10, lit=128)
    a.v_lshrrev_b32(10, IMM(8), 10)
    a.v_add_nc_u32(10, V(6), 10)
    a.v_min_u32(10, LIT, 10, lit=255)
    a.v_lshlrev_b32(10, IMM(16), 10)

    # g = min(255, sg + ((dg * inv + 128) >> 8))
    a.v_lshrrev_b32(11, IMM(8), 4)
    a.v_and_b32(11, LIT, 11, lit=0xFF)
    a.v_mul_u32_u24(11, V(11), 9)
    a.v_add_nc_u32(11, LIT, 11, lit=128)
    a.v_lshrrev_b32(11, IMM(8), 11)
    a.v_add_nc_u32(11, V(7), 11)
    a.v_min_u32(11, LIT, 11, lit=255)
    a.v_lshlrev_b32(11, IMM(8), 11)
    a.v_or_b32(10, V(10), 11)

    # b = min(255, sb + ((db * inv + 128) >> 8))
    a.v_and_b32(11, LIT, 4, lit=0xFF)
    a.v_mul_u32_u24(11, V(11), 9)
    a.v_add_nc_u32(11, LIT, 11, lit=128)
    a.v_lshrrev_b32(11, IMM(8), 11)
    a.v_add_nc_u32(11, V(8), 11)
    a.v_min_u32(11, LIT, 11, lit=255)
    a.v_or_b32(10, V(10), 11)

    # When sa == 0: keep exact dp (avoids rounding +128>>8 = 0 diff on alpha byte);
    # when sa == 255: exact (sr<<16)|(sg<<8)|sb (inv == 0 -> (dr*0+128)>>8 == 0 so already exact!).
    a.v_cmp_eq_u32(IMM(0), 5)                  # vcc = (sa == 0)
    a.v_cndmask_b32(10, V(10), 4)
    a.global_store_dword(2, 10, 0, glc=1)

    a.label("done")
    a.s_endpgm()
    return a.resolve()


def build_wm_cursor_blend(arch="gfx10"):
    """Straight-alpha 0xAARRGGBB cursor overlay (<= 24x24).
    Matches wm.c:cur_overlay_back() bit-for-bit.
    grid = (1, cr_h, 1), local = (32, 1, 1).
    USER_SGPR = 8, TGID_X_EN = 1, TGID_Y_EN = 1:
      s[0:1] = dst_base (dst_mc + (cr.y0*dst_pitch + cr.x0)*4)
      s[2:3] = cur_base (cursor_lut_mc + (shape*24*24 + (cr.y0-c.y0)*24 + (cr.x0-c.x0))*4)
      s4     = dst_stride_bytes
      s5     = cur_stride_bytes (96)
      s6     = rect_w (<= 24)
      s7     = 0
      s8     = tgid_x (0)
      s9     = tgid_y
    VGPRS=2 (v0..v10), SGPRS=2 (s0..s11)."""
    a = Asm(arch)
    _emit_mask_x(a, 6, 8, 1, 2, 10, "done")
    a.s_mul_i32(10, 9, 4)
    a.s_add_u32(0, 0, 10); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(10, 9, 5)
    a.s_add_u32(2, 2, 10); a.s_addc_u32(3, 3, IMM(0))
    a.v_lshlrev_b32(2, IMM(2), 1)              # v2 = lx * 4
    a.global_load_dword(3, 2, 2)               # v3 = cp (0xAARRGGBB)
    a.global_load_dword(4, 2, 0)               # v4 = dp
    a.s_waitcnt(0)
    a.v_lshrrev_b32(5, IMM(24), 3)             # v5 = ca
    _emit_gfx_mix(a, 6, 3, 4, 5, 7, 8, 9, 10)
    a.v_cmp_eq_u32(IMM(0), 5)                  # vcc = (ca == 0)
    a.v_cndmask_b32(6, V(6), 4)                # preserve dp verbatim if ca == 0
    a.global_store_dword(2, 6, 0, glc=1)
    a.label("done")
    a.s_endpgm()
    return a.resolve()


COMP_SHADER_SLOT_BYTES = 0x0400  # 1 KB per shader slot inside STAGE_COMP_CODE_OFF (16 KB)


def comp_shader_reg_usage(words, user_sgprs, tgid_x=True, tgid_y=True, arch="gfx10"):
    """Scan assembled GFX10.3/GFX11 Wave32 words and return (vgprs_field, sgprs_field, max_v, max_s).
    Wave32 VGPR granule = 8 ((vgprs + 1) * 8); SGPR granule = 8 (+2 VCC margin)."""
    max_v = 0
    max_s = user_sgprs + (1 if tgid_x else 0) + (1 if tgid_y else 0) - 1

    def note_s(code):
        nonlocal max_s
        if code < 106 and code > max_s:
            max_s = code

    def note_src9(code):
        nonlocal max_v
        if code < 106:
            note_s(code)
        elif 256 <= code < 512 and (code - 256) > max_v:
            max_v = code - 256

    def note_v(reg):
        nonlocal max_v
        if reg > max_v:
            max_v = reg

    pc = 0
    n = len(words)
    while pc < n:
        w = words[pc]
        pc += 1
        if (w >> 23) == 0x17F:  # SOPP
            continue
        if (w >> 23) == 0x17E:  # SOPC
            a, b = w & 0xFF, (w >> 8) & 0xFF
            if a == 255 or b == 255:
                pc += 1
            note_s(a)
            note_s(b)
            continue
        if (w >> 23) == 0x17D:  # SOP1
            sdst, a = (w >> 16) & 0x7F, w & 0xFF
            if a == 255:
                pc += 1
            note_s(sdst)
            note_s(a)
            continue
        if (w >> 30) == 2:      # SOP2
            sdst, b, a = (w >> 16) & 0x7F, (w >> 8) & 0xFF, w & 0xFF
            if a == 255 or b == 255:
                pc += 1
            note_s(sdst)
            note_s(a)
            note_s(b)
            continue
        if (w >> 26) == 0x37:   # FLAT / GLOBAL
            w1 = words[pc]
            pc += 1
            op = (w >> 18) & 0x7F
            if arch == "gfx11":
                ndw = {0x14: 1, 0x15: 2, 0x17: 4, 0x1A: 1, 0x1B: 2, 0x1D: 4}.get(op, 1)
                is_store = op in (0x1A, 0x1B, 0x1D)
            else:
                ndw = {0x0C: 1, 0x0D: 2, 0x0E: 4, 0x1C: 1, 0x1D: 2, 0x1E: 4}.get(op, 1)
                is_store = op >= 0x1C
            vaddr = w1 & 0xFF
            vdata = (w1 >> 8) & 0xFF
            saddr = (w1 >> 16) & 0x7F
            vdst = (w1 >> 24) & 0xFF
            note_v(vaddr)
            if is_store:
                note_v(vdata + ndw - 1)
            else:
                note_v(vdst + ndw - 1)
            if saddr < 106:
                note_s(saddr + 1)
            continue
        if (w >> 25) == 0x3F:   # VOP1
            vdst, src0 = (w >> 17) & 0xFF, w & 0x1FF
            if src0 == 255:
                pc += 1
            note_v(vdst)
            note_src9(src0)
            continue
        if (w >> 25) == 0x3E:   # VOPC
            vsrc1, src0 = (w >> 9) & 0xFF, w & 0x1FF
            if src0 == 255:
                pc += 1
            note_v(vsrc1)
            note_src9(src0)
            continue
        if (w >> 31) == 0:      # VOP2
            vdst, vsrc1, src0 = (w >> 17) & 0xFF, (w >> 9) & 0xFF, w & 0x1FF
            if src0 == 255:
                pc += 1
            note_v(vdst)
            note_v(vsrc1)
            note_src9(src0)
            continue
        raise ValueError(f"comp_shader_reg_usage: unsupported encoding 0x{w:08X} at pc={pc - 1}")

    vgprs = max_v // 8
    sgprs = (max_s + 2) // 8
    return vgprs, sgprs, max_v, max_s


def _emit_avg4_bgra(a, vp0, vp1, vp2, vp3, vb, vg, vr, vt):
    """Compute rounded 2x2 average of 4 BGRA8888 pixels into vb, vg, vr."""
    a.v_and_b32(vb, LIT, vp0, lit=0xFF)
    a.v_and_b32(vt, LIT, vp1, lit=0xFF); a.v_add_nc_u32(vb, V(vb), vt)
    a.v_and_b32(vt, LIT, vp2, lit=0xFF); a.v_add_nc_u32(vb, V(vb), vt)
    a.v_and_b32(vt, LIT, vp3, lit=0xFF); a.v_add_nc_u32(vb, V(vb), vt)
    a.v_add_nc_u32(vb, IMM(2), vb); a.v_lshrrev_b32(vb, IMM(2), vb)

    a.v_lshrrev_b32(vg, IMM(8), vp0); a.v_and_b32(vg, LIT, vg, lit=0xFF)
    a.v_lshrrev_b32(vt, IMM(8), vp1); a.v_and_b32(vt, LIT, vt, lit=0xFF); a.v_add_nc_u32(vg, V(vg), vt)
    a.v_lshrrev_b32(vt, IMM(8), vp2); a.v_and_b32(vt, LIT, vt, lit=0xFF); a.v_add_nc_u32(vg, V(vg), vt)
    a.v_lshrrev_b32(vt, IMM(8), vp3); a.v_and_b32(vt, LIT, vt, lit=0xFF); a.v_add_nc_u32(vg, V(vg), vt)
    a.v_add_nc_u32(vg, IMM(2), vg); a.v_lshrrev_b32(vg, IMM(2), vg)

    a.v_lshrrev_b32(vr, IMM(16), vp0); a.v_and_b32(vr, LIT, vr, lit=0xFF)
    a.v_lshrrev_b32(vt, IMM(16), vp1); a.v_and_b32(vt, LIT, vt, lit=0xFF); a.v_add_nc_u32(vr, V(vr), vt)
    a.v_lshrrev_b32(vt, IMM(16), vp2); a.v_and_b32(vt, LIT, vt, lit=0xFF); a.v_add_nc_u32(vr, V(vr), vt)
    a.v_lshrrev_b32(vt, IMM(16), vp3); a.v_and_b32(vt, LIT, vt, lit=0xFF); a.v_add_nc_u32(vr, V(vr), vt)
    a.v_add_nc_u32(vr, IMM(2), vr); a.v_lshrrev_b32(vr, IMM(2), vr)


def _emit_rgb_to_y(a, vb, vg, vr, v_out_y, vt):
    """v_out_y = ((66*R + 129*G + 25*B + 128) >> 8) + 16  (BT.601 studio range [16..235])."""
    a.v_mul_u32_u24(v_out_y, LIT, vb, lit=25)
    a.v_mul_u32_u24(vt, LIT, vg, lit=129)
    a.v_add_nc_u32(v_out_y, V(v_out_y), vt)
    a.v_mul_u32_u24(vt, LIT, vr, lit=66)
    a.v_add_nc_u32(v_out_y, V(v_out_y), vt)
    a.v_add_nc_u32(v_out_y, LIT, v_out_y, lit=128)
    a.v_lshrrev_b32(v_out_y, IMM(8), v_out_y)
    a.v_add_nc_u32(v_out_y, IMM(16), v_out_y)


def _emit_bgra_to_y(a, v_pix, v_out_y, vt0, vt1):
    """v_out_y = ((66*R + 129*G + 25*B + 128) >> 8) + 16  (BT.601 studio range [16..235])."""
    a.v_and_b32(vt0, LIT, v_pix, lit=0xFF)          # B
    a.v_mul_u32_u24(v_out_y, LIT, vt0, lit=25)
    a.v_lshrrev_b32(vt0, IMM(8), v_pix)
    a.v_and_b32(vt0, LIT, vt0, lit=0xFF)            # G
    a.v_mul_u32_u24(vt1, LIT, vt0, lit=129)
    a.v_add_nc_u32(v_out_y, V(v_out_y), vt1)
    a.v_lshrrev_b32(vt0, IMM(16), v_pix)
    a.v_and_b32(vt0, LIT, vt0, lit=0xFF)            # R
    a.v_mul_u32_u24(vt1, LIT, vt0, lit=66)
    a.v_add_nc_u32(v_out_y, V(v_out_y), vt1)
    a.v_add_nc_u32(v_out_y, LIT, v_out_y, lit=128)
    a.v_lshrrev_b32(v_out_y, IMM(8), v_out_y)
    a.v_add_nc_u32(v_out_y, IMM(16), v_out_y)


def build_wm_capture_y(arch="gfx10"):
    """BGRA8888 -> planar I420 Y plane (4 pixels per lane, dword store).
    Native (s7==4): 1:1 pixel conversion. Half-res (s7==8): 2x2 box-filtered downscale.
    grid = (ceil((out_w/4)/32), out_h, 1), local = (32, 1, 1).
    USER_SGPR = 8, TGID_X_EN = 1, TGID_Y_EN = 1:
      s[0:1] = dst_y_base
      s[2:3] = src_bgra_base
      s4     = dst_stride_bytes (out_w, multiple of 8)
      s5     = src_row_stride_bytes (src_pitch_bytes << scale_shift)
      s6     = out_w_dw (out_w / 4)
      s7     = src_px_step_bytes (4 << scale_shift)
      s8     = tgid_x
      s9     = tgid_y."""
    a = Asm(arch)
    _emit_mask_x(a, 6, 8, 1, 2, 10, "done")
    a.s_mul_i32(10, 9, 4)
    a.s_add_u32(0, 0, 10); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(10, 9, 5)
    a.s_add_u32(2, 2, 10); a.s_addc_u32(3, 3, IMM(0))

    a.v_lshlrev_b32(2, IMM(2), 1)                   # v2 = dst dword byte off = lx * 4
    a.s_lshl_b32(11, 7, IMM(2))                     # s11 = 4 * src_px_step_bytes
    a.v_mul_u32_u24(3, S(11), 1)                    # v3 = src byte off for pixel 0

    a.s_cmp_eq_u32(7, IMM(4))
    a.s_cbranch_scc1("fast_1x")

    # --- Half-res (scale=1): 2x2 box-filtered luma in a compact 4-pixel loop ---
    a.s_lshr_b32(14, 5, IMM(1))                     # s14 = src_pitch_bytes
    a.s_add_u32(12, 2, 14); a.s_addc_u32(13, 3, IMM(0))  # s[12:13] = row 1 base
    a.v_mov_b32(11, IMM(0))                         # v11 = packed 4 Y bytes
    a.s_mov_b32(15, IMM(0))                         # s15 = bit shift (0, 8, 16, 24)
    a.label("box_loop")
    a.global_load_dwordx2(4, 3, 2)                  # v4=p00, v5=p01
    a.global_load_dwordx2(6, 3, 12)                 # v6=p10, v7=p11
    a.s_waitcnt(0)
    _emit_avg4_bgra(a, 4, 5, 6, 7, 8, 9, 10, 12)
    _emit_rgb_to_y(a, 8, 9, 10, 13, 12)
    a.v_lshlrev_b32(13, S(15), 13)
    a.v_or_b32(11, V(11), 13)
    a.v_add_nc_u32(3, IMM(8), 3)
    a.s_add_u32(15, 15, IMM(8))
    a.s_cmp_lt_u32(15, IMM(32))
    a.s_cbranch_scc1("box_loop")
    a.global_store_dword(2, 11, 0, glc=1)
    a.s_branch("done")

    # --- Native (scale=0): 4-pixel direct path ---
    a.label("fast_1x")
    a.v_add_nc_u32(4, IMM(4), 3)                    # v4 = src off for pixel 1
    a.v_add_nc_u32(5, IMM(4), 4)                    # v5 = src off for pixel 2
    a.v_add_nc_u32(6, IMM(4), 5)                    # v6 = src off for pixel 3

    a.global_load_dword(7, 3, 2)
    a.global_load_dword(8, 4, 2)
    a.global_load_dword(9, 5, 2)
    a.global_load_dword(10, 6, 2)
    a.s_waitcnt(0)

    _emit_bgra_to_y(a, 7, 11, 12, 13)               # v11 = y0
    _emit_bgra_to_y(a, 8, 14, 12, 13)
    a.v_lshlrev_b32(14, IMM(8), 14)
    a.v_or_b32(11, V(11), 14)
    _emit_bgra_to_y(a, 9, 14, 12, 13)
    a.v_lshlrev_b32(14, IMM(16), 14)
    a.v_or_b32(11, V(11), 14)
    _emit_bgra_to_y(a, 10, 14, 12, 13)
    a.v_lshlrev_b32(14, IMM(24), 14)
    a.v_or_b32(11, V(11), 14)

    a.global_store_dword(2, 11, 0, glc=1)
    a.label("done")
    a.s_endpgm()
    return a.resolve()


def _emit_rgb_to_uv(a, vb, vg, vr, v_u, v_v, vt):
    """BT.601 studio chroma [16..240], pure unsigned arithmetic (always >= 4336 before >>8):
       U = (32896 + 112*B - 38*R - 74*G) >> 8
       V = (32896 + 112*R - 94*G - 18*B) >> 8."""
    # U
    a.v_mul_u32_u24(v_u, LIT, vb, lit=112)
    a.v_add_nc_u32(v_u, LIT, v_u, lit=32896)
    a.v_mul_u32_u24(vt, LIT, vr, lit=38)
    a.v_sub_nc_u32(v_u, V(v_u), vt)
    a.v_mul_u32_u24(vt, LIT, vg, lit=74)
    a.v_sub_nc_u32(v_u, V(v_u), vt)
    a.v_lshrrev_b32(v_u, IMM(8), v_u)

    # V
    a.v_mul_u32_u24(v_v, LIT, vr, lit=112)
    a.v_add_nc_u32(v_v, LIT, v_v, lit=32896)
    a.v_mul_u32_u24(vt, LIT, vg, lit=94)
    a.v_sub_nc_u32(v_v, V(v_v), vt)
    a.v_mul_u32_u24(vt, LIT, vb, lit=18)
    a.v_sub_nc_u32(v_v, V(v_v), vt)
    a.v_lshrrev_b32(v_v, IMM(8), v_v)


def build_wm_capture_uv(arch="gfx10"):
    """BGRA8888 -> planar I420 U & V planes (4 box-filtered chroma samples per lane, dword stores).
    grid = (ceil((out_w/8)/32), out_h/2, 1), local = (32, 1, 1).
    USER_SGPR = 10, TGID_X_EN = 1, TGID_Y_EN = 1:
      s[0:1] = dst_u_base
      s[2:3] = dst_v_base
      s[4:5] = src_bgra_base
      s6     = dst_uv_stride_bytes (out_w / 2, multiple of 4)
      s7     = src_row_stride_2x (src_pitch_bytes << (1 + scale_shift))
      s8     = out_uv_dw (out_w / 8)
      s9     = src_px_step_2x (8 << scale_shift)
      s10    = tgid_x
      s11    = tgid_y."""
    a = Asm(arch)
    _emit_mask_x(a, 8, 10, 1, 2, 12, "done")
    a.s_mul_i32(12, 11, 6)
    a.s_add_u32(0, 0, 12); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 12); a.s_addc_u32(3, 3, IMM(0))
    a.s_mul_i32(12, 11, 7)
    a.s_add_u32(4, 4, 12); a.s_addc_u32(5, 5, IMM(0))

    # Row 1 base for 2x2 chroma averaging: s[12:13] = s[4:5] + (s7 >> 1)
    a.s_lshr_b32(14, 7, IMM(1))
    a.s_add_u32(12, 4, 14); a.s_addc_u32(13, 5, IMM(0))

    a.v_lshlrev_b32(2, IMM(2), 1)                   # v2 = dst dword byte off = lx * 4
    a.s_lshl_b32(16, 9, IMM(2))                     # s16 = 4 * src_px_step_2x
    a.v_mul_u32_u24(3, S(16), 1)                    # v3 = src off for sample 0

    a.v_mov_b32(11, IMM(0))                         # v11 = packed 4 U bytes
    a.v_mov_b32(12, IMM(0))                         # v12 = packed 4 V bytes
    a.s_mov_b32(15, IMM(0))                         # s15 = bit shift (0, 8, 16, 24)
    a.label("uv_loop")
    a.global_load_dwordx2(4, 3, 4)                  # v4=p00, v5=p01
    a.global_load_dwordx2(6, 3, 12)                 # v6=p10, v7=p11
    a.s_waitcnt(0)
    _emit_avg4_bgra(a, 4, 5, 6, 7, 8, 9, 10, 15)
    _emit_rgb_to_uv(a, 8, 9, 10, 13, 14, 15)
    a.v_lshlrev_b32(13, S(15), 13); a.v_or_b32(11, V(11), 13)
    a.v_lshlrev_b32(14, S(15), 14); a.v_or_b32(12, V(12), 14)
    a.v_add_nc_u32(3, S(9), 3)
    a.s_add_u32(15, 15, IMM(8))
    a.s_cmp_lt_u32(15, IMM(32))
    a.s_cbranch_scc1("uv_loop")

    a.global_store_dword(2, 11, 0, glc=1)
    a.global_store_dword(2, 12, 2, glc=1)
    a.label("done")
    a.s_endpgm()
    return a.resolve()


def _emit_bilerp_chan(a, v_out, shift, vp00, vp01, vp10, vp11,
                      v_wx0, v_wx1, s_wy0, s_wy1, vt0, vt1, vt2):
    """Bilinearly interpolate one 8-bit channel (at bit offset `shift`) of 4 BGRA pixels.
    Computes exact rounded 8-bit fixed-point lerp:
      top = (c00 * wx0 + c01 * wx1 + 128) >> 8
      bot = (c10 * wx0 + c11 * wx1 + 128) >> 8
      res = (top * wy0 + bot * wy1 + 128) >> 8
    Exact identity on solid colors for all c in [0..255] and fx, fy in [0..255]."""
    if shift == 0:
        a.v_and_b32(vt0, LIT, vp00, lit=0xFF)
        a.v_and_b32(vt1, LIT, vp01, lit=0xFF)
    else:
        a.v_lshrrev_b32(vt0, IMM(shift), vp00)
        a.v_and_b32(vt0, LIT, vt0, lit=0xFF)
        a.v_lshrrev_b32(vt1, IMM(shift), vp01)
        a.v_and_b32(vt1, LIT, vt1, lit=0xFF)
    a.v_mul_u32_u24(vt0, V(vt0), v_wx0)
    a.v_mul_u32_u24(vt1, V(vt1), v_wx1)
    a.v_add_nc_u32(vt0, V(vt0), vt1)
    a.v_add_nc_u32(vt0, LIT, vt0, lit=128)
    a.v_lshrrev_b32(vt0, IMM(8), vt0)

    if shift == 0:
        a.v_and_b32(vt1, LIT, vp10, lit=0xFF)
        a.v_and_b32(vt2, LIT, vp11, lit=0xFF)
    else:
        a.v_lshrrev_b32(vt1, IMM(shift), vp10)
        a.v_and_b32(vt1, LIT, vt1, lit=0xFF)
        a.v_lshrrev_b32(vt2, IMM(shift), vp11)
        a.v_and_b32(vt2, LIT, vt2, lit=0xFF)
    a.v_mul_u32_u24(vt1, V(vt1), v_wx0)
    a.v_mul_u32_u24(vt2, V(vt2), v_wx1)
    a.v_add_nc_u32(vt1, V(vt1), vt2)
    a.v_add_nc_u32(vt1, LIT, vt1, lit=128)
    a.v_lshrrev_b32(vt1, IMM(8), vt1)

    a.v_mul_u32_u24(vt0, S(s_wy0), vt0)
    a.v_mul_u32_u24(vt1, S(s_wy1), vt1)
    a.v_add_nc_u32(vt0, V(vt0), vt1)
    a.v_add_nc_u32(vt0, LIT, vt0, lit=128)
    if shift == 0:
        a.v_lshrrev_b32(v_out, IMM(8), vt0)
    else:
        a.v_lshrrev_b32(vt0, IMM(8), vt0)
        a.v_lshlrev_b32(vt0, IMM(shift), vt0)
        a.v_or_b32(v_out, V(v_out), vt0)


def build_wm_scale_blit(arch="gfx10"):
    """Bilinear 2D upscale/blit from logical BGRA8888 surface to native scanout rect.
    grid = (ceil(rect_w/32), rect_h, 1), local = (32, 1, 1).
    USER_SGPR = 13, TGID_X_EN = 1, TGID_Y_EN = 1:
      s[0:1] = dst_base (dst_mc + (dst_y0*dst_pitch + dst_x0)*4)
      s[2:3] = src_base (logical VRAM surface base at (0,0))
      s4     = dst_stride_bytes
      s5     = src_stride_bytes
      s6     = rect_w
      s7     = src_max_x (src_w - 1)
      s8     = src_max_y (src_h - 1)
      s9     = u0_fp     (16.16 starting source X coord for lx = 0)
      s10    = v0_fp     (16.16 starting source Y coord for tgid_y = 0)
      s11    = step_x_fp (16.16 source X increment per dst pixel; fits in u24)
      s12    = step_y_fp (16.16 source Y increment per dst row)
      s13    = tgid_x
      s14    = tgid_y
    VGPRS=1 (v0..v13), SGPRS=2 (s0..s21)."""
    a = Asm(arch)
    _emit_mask_x(a, 6, 13, 1, 2, 15, "done")

    # dst_row = dst_base + tgid_y * dst_stride
    a.s_mul_i32(15, 14, 4)
    a.s_add_u32(0, 0, 15); a.s_addc_u32(1, 1, IMM(0))

    # sv = min(v0_fp + tgid_y * step_y_fp, src_max_y << 16)
    a.s_mul_i32(15, 14, 12)
    a.s_add_u32(15, 10, 15)
    a.s_lshl_b32(16, 8, IMM(16))
    a.s_cmp_lt_u32(15, 16)
    a.s_cbranch_scc1("sv_ok")
    a.s_mov_b32(15, 16)
    a.label("sv_ok")

    # s16 = y0, s17 = wy1 (0..255), s18 = wy0 (1..256), s19 = y1 = min(y0 + 1, src_max_y)
    a.s_lshr_b32(16, 15, IMM(16))
    a.s_lshr_b32(17, 15, IMM(8))
    a.s_and_b32(17, 17, LIT, lit=0xFF)
    a.s_sub_u32(18, LIT, 17, lit=256)
    a.s_add_u32(19, 16, IMM(1))
    a.s_cmp_lt_u32(19, 8)
    a.s_cbranch_scc1("y1_ok")
    a.s_mov_b32(19, 8)
    a.label("y1_ok")

    # s[20:21] = src_row0 = src_base + y0 * src_stride
    # s[2:3]   = src_row1 = src_base + y1 * src_stride
    a.s_mul_i32(15, 16, 5)
    a.s_add_u32(20, 2, 15); a.s_addc_u32(21, 3, IMM(0))
    a.s_mul_i32(15, 19, 5)
    a.s_add_u32(2, 2, 15); a.s_addc_u32(3, 3, IMM(0))

    # s15 = max_u_fp = src_max_x << 16
    a.s_lshl_b32(15, 7, IMM(16))

    # v2 = lx * 4 (dst byte off)
    # v3 = vu = min(u0_fp + lx * step_x_fp, max_u_fp)
    a.v_lshlrev_b32(2, IMM(2), 1)
    a.v_mul_u32_u24(3, S(11), 1)
    a.v_add_nc_u32(3, S(9), 3)
    a.v_min_u32(3, S(15), 3)

    # v4 = x0, v5 = wx1 (0..255), v6 = wx0 (1..256), v7 = x1 = min(x0 + 1, src_max_x)
    a.v_lshrrev_b32(4, IMM(16), 3)
    a.v_lshrrev_b32(5, IMM(8), 3)
    a.v_and_b32(5, LIT, 5, lit=0xFF)
    a.v_sub_nc_u32(6, LIT, 5, lit=256)
    a.v_add_nc_u32(7, IMM(1), 4)
    a.v_min_u32(7, S(7), 7)
    a.v_lshlrev_b32(4, IMM(2), 4)
    a.v_lshlrev_b32(7, IMM(2), 7)

    # Load 2x2 neighborhood (v8=p00, v9=p01, v10=p10, v11=p11)
    a.global_load_dword(8, 4, 20)
    a.global_load_dword(9, 7, 20)
    a.global_load_dword(10, 4, 2)
    a.global_load_dword(11, 7, 2)
    a.s_waitcnt(0)

    # Bilinear interpolate B, G, R into v13 (scratch: v3, v4, v7)
    _emit_bilerp_chan(a, 13, 0,  8, 9, 10, 11, 6, 5, 18, 17, 3, 4, 7)
    _emit_bilerp_chan(a, 13, 8,  8, 9, 10, 11, 6, 5, 18, 17, 3, 4, 7)
    _emit_bilerp_chan(a, 13, 16, 8, 9, 10, 11, 6, 5, 18, 17, 3, 4, 7)

    a.global_store_dword(2, 13, 0, glc=1)
    a.label("done")
    a.s_endpgm()
    return a.resolve()


COMP_SHADER_SPECS = [
    ("k_gfx1030_wm_blit_rect",    "WM_BLIT_RECT",    build_wm_blit_rect,    8,  0x0000),
    ("k_gfx1030_wm_shadow_rect",  "WM_SHADOW_RECT",  build_wm_shadow_rect,  14, 0x0400),
    ("k_gfx1030_wm_rounded_edge", "WM_ROUNDED_EDGE", build_wm_rounded_edge, 14, 0x0800),
    ("k_gfx1030_wm_alpha_rect",   "WM_ALPHA_RECT",   build_wm_alpha_rect,   10, 0x0C00),
    ("k_gfx1030_wm_cursor_blend", "WM_CURSOR_BLEND", build_wm_cursor_blend, 8,  0x1000),
    ("k_gfx1030_wm_capture_y",    "WM_CAPTURE_Y",    build_wm_capture_y,    8,  0x1400),
    ("k_gfx1030_wm_capture_uv",   "WM_CAPTURE_UV",   build_wm_capture_uv,   10, 0x1800),
    ("k_gfx1030_wm_scale_blit",   "WM_SCALE_BLIT",   build_wm_scale_blit,   13, 0x1C00),
]

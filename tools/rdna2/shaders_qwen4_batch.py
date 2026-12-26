"""Shaders: batched Qwen4-Exp prefill (HC, GDN, QSA BF16, expert-grouped MoE gather/scatter)."""

from .asm import Asm, IMM, LIT, V, f32_bits, waitcnt_imm


def build_hc_rmsnorm_batch_f32():
    """Batched grouped RMSNorm across B tokens and hc streams: Out[t, s, :] = rmsnorm(X[t, s, :], w[s, :]).
    Grid: (hc, B, 1), Local: (32, 1, 1).
    USER_SGPR=10, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=X, s[2:3]=w, s[4:5]=Out, s6=D (mult of 128), s7=eps, s8=hc, s9=0, s10=wgid_x (s), s11=wgid_y (t).
    VGPRS=1 (16: v0..v11), SGPRS=1 (16: s0..s14)."""
    a = Asm()
    # w += s * D * 4
    a.s_mul_i32(12, 10, 6)
    a.s_lshl_b32(12, 12, IMM(2))
    a.s_add_u32(2, 2, 12); a.s_addc_u32(3, 3, IMM(0))
    # X, Out += (t * hc + s) * D * 4
    a.s_mul_i32(13, 11, 8)
    a.s_add_u32(13, 13, 10)
    a.s_mul_i32(13, 13, 6)
    a.s_lshl_b32(13, 13, IMM(2))
    a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(4, 4, 13); a.s_addc_u32(5, 5, IMM(0))
    a.s_mov_b32(14, LIT, lit=512)
    a.v_mov_b32(2, IMM(0))
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(12, IMM(0))
    a.label("sum_loop")
    a.global_load_dwordx4(4, 1, 0)
    a.s_waitcnt(0)
    for k in range(4):
        a.v_fmac_f32(2, V(4 + k), 4 + k)
    a.v_add_nc_u32(1, 14, 1)
    a.s_add_u32(12, 12, LIT, lit=128)
    a.s_cmp_lt_u32(12, 6)
    a.s_cbranch_scc1("sum_loop")
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(0)
        a.v_add_f32(2, V(2), 3)
    a.v_cvt_f32_u32(3, 6)
    a.v_rcp_f32(3, V(3))
    a.v_mul_f32(2, V(2), 3)
    a.v_add_f32(2, 7, 2)
    a.v_rsq_f32(2, V(2))
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(12, IMM(0))
    a.label("norm_loop")
    a.global_load_dwordx4(4, 1, 0)
    a.global_load_dwordx4(8, 1, 2)
    a.s_waitcnt(0)
    for k in range(4):
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(4 + k, V(4 + k), 8 + k)
    a.global_store_dwordx4(1, 4, 4, glc=1)
    a.v_add_nc_u32(1, 14, 1)
    a.s_add_u32(12, 12, LIT, lit=128)
    a.s_cmp_lt_u32(12, 6)
    a.s_cbranch_scc1("norm_loop")
    a.s_endpgm()
    return a.resolve()


def build_hc_combine_batch_f32():
    """Batched HC scatter combine: res_hc[t, s, i] += (2 / (1 + exp(-inject[t, s]))) * block_out[t, i].
    Grid: (D/32, B, 1), Local: (32, 1, 1).
    USER_SGPR=10, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=res_hc, s[2:3]=block_out, s[4:5]=inject_base, s6=hc, s7=D*4,
      s8=lo_stride_bytes, s9=0, s10=wgid_x, s11=wgid_y (t).
    VGPRS=0 (8: v0..v7), SGPRS=2 (24: s0..s17)."""
    a = Asm()
    nb = 4
    a.s_mul_i32(12, 11, 7)                 # s12 = t * D * 4
    a.s_add_u32(2, 2, 12); a.s_addc_u32(3, 3, IMM(0))
    a.s_mul_i32(13, 12, 6)                 # s13 = t * hc * D * 4
    a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(14, 11, 8)                 # s14 = t * lo_stride_bytes
    a.s_add_u32(4, 4, 14); a.s_addc_u32(5, 5, IMM(0))
    a.s_lshl_b32(9, 10, IMM(7))            # s9 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 9, 1)                # v1 = i * 4
    a.global_load_dword(2, 1, 2)           # v2 = block_out[t, i]
    a.s_mov_b32(9, 6)                      # s9 = streams remaining
    a.s_mov_b32(10, IMM(0))                # s10 = inject byte offset
    a.label("grp")
    a.s_cmp_eq_u32(9, IMM(0))
    a.s_cbranch_scc1("done")
    a.s_mov_b32(16, 0); a.s_mov_b32(17, 1)
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.s_load_dword(11 + k, 4, 10)
        a.global_load_dword(3 + k, 1, 0)
        a.s_add_u32(0, 0, 7); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(10, 10, IMM(4))
    a.label("ld_end")
    a.s_waitcnt(0)
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("st_end")
        a.v_mov_b32(7, 11 + k)
        a.v_mul_f32(7, LIT, 7, lit=0xBFB8AA3B)
        a.v_exp_f32(7, V(7))
        a.v_add_f32(7, LIT, 7, lit=0x3F800000)
        a.v_rcp_f32(7, V(7))
        a.v_mul_f32(7, LIT, 7, lit=0x40000000)
        a.v_fmac_f32(3 + k, V(7), 2)
        a.global_store_dword(1, 3 + k, 16, glc=1)
        a.s_add_u32(16, 16, 7); a.s_addc_u32(17, 17, IMM(0))
    a.label("st_end")
    a.s_cmp_le_u32(9, IMM(nb))
    a.s_cbranch_scc1("done")
    a.s_sub_u32(9, 9, IMM(nb))
    a.s_branch("grp")
    a.label("done")
    a.s_endpgm()
    return a.resolve()


def build_hc_silu_scale_batch_f32():
    """Batched in-place lo[t, i] *= inv_hc; if (i < lr) lo[t, i] = silu(lo[t, i]).
    Grid: (Mp_di/32, B, 1), Local: (32, 1, 1).
    USER_SGPR=6, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=lo_base, s2=lr, s3=inv_hc_f32, s4=lo_stride_bytes, s5=0, s6=wgid_x, s7=wgid_y (t).
    VGPRS=0 (8: v0..v5), SGPRS=1 (16: s0..s9)."""
    a = Asm()
    a.s_mul_i32(8, 7, 4)                   # s8 = t * lo_stride_bytes
    a.s_add_u32(0, 0, 8); a.s_addc_u32(1, 1, IMM(0))
    a.s_lshl_b32(9, 6, IMM(5))             # s9 = wgid_x * 32
    a.v_add_nc_u32(1, 9, 0)                # v1 = i
    a.v_lshlrev_b32(2, IMM(2), 1)          # v2 = i * 4
    a.global_load_dword(3, 2, 0)
    a.s_waitcnt(0)
    a.v_mul_f32(3, 3, 3)                   # v3 = lo[t, i] * inv_hc
    a.v_mul_f32(4, LIT, 3, lit=0xBFB8AA3B)
    a.v_exp_f32(4, V(4))
    a.v_add_f32(4, LIT, 4, lit=0x3F800000)
    a.v_rcp_f32(4, V(4))
    a.v_mul_f32(4, V(3), 4)
    a.v_mov_b32(5, 2)
    a.v_cmp_lt_u32(V(1), 5)
    a.v_cndmask_b32(3, V(3), 4)
    a.global_store_dword(2, 3, 0, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_hc_collapse_batch_f32():
    """Batched HC gated mean collapse: out[t, i] = inv_hc * sum_s(xn[t, s, i] * sigmoid(gate[t, s, i])).
    Grid: (D/32, B, 1), Local: (32, 1, 1).
    USER_SGPR=10, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=xn, s[2:3]=gate, s[4:5]=out, s6=hc, s7=D*4, s8=inv_hc_f32, s9=0, s10=wgid_x, s11=wgid_y (t).
    VGPRS=1 (16: v0..v10), SGPRS=1 (16: s0..s14)."""
    a = Asm()
    nb = 4
    a.s_mul_i32(12, 11, 7)                 # s12 = t * D * 4
    a.s_add_u32(4, 4, 12); a.s_addc_u32(5, 5, IMM(0))
    a.s_mul_i32(13, 12, 6)                 # s13 = t * hc * D * 4
    a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 13); a.s_addc_u32(3, 3, IMM(0))
    a.s_lshl_b32(14, 10, IMM(7))           # s14 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 14, 1)               # v1 = i * 4
    a.v_mov_b32(2, IMM(0))
    a.s_mov_b32(10, 6)                     # s10 = streams remaining
    a.label("grp")
    a.s_cmp_eq_u32(10, IMM(0))
    a.s_cbranch_scc1("done")
    for k in range(nb):
        a.s_cmp_le_u32(10, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.global_load_dword(3 + k, 1, 0)
        a.global_load_dword(7 + k, 1, 2)
        a.s_add_u32(0, 0, 7); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(2, 2, 7); a.s_addc_u32(3, 3, IMM(0))
    a.label("ld_end")
    a.s_waitcnt(0)
    for k in range(nb):
        a.s_cmp_le_u32(10, IMM(k))
        a.s_cbranch_scc1("acc_end")
        g = 7 + k
        a.v_mul_f32(g, LIT, g, lit=0xBFB8AA3B)
        a.v_exp_f32(g, V(g))
        a.v_add_f32(g, LIT, g, lit=0x3F800000)
        a.v_rcp_f32(g, V(g))
        a.v_fmac_f32(2, V(3 + k), g)
    a.label("acc_end")
    a.s_cmp_le_u32(10, IMM(nb))
    a.s_cbranch_scc1("done")
    a.s_sub_u32(10, 10, IMM(nb))
    a.s_branch("grp")
    a.label("done")
    a.v_mul_f32(2, 8, 2)
    a.global_store_dword(1, 2, 4, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_gdn_conv_silu_batch_f32():
    """Batched depthwise causal conv1d (d_conv=4) + SiLU over B tokens in 1 dispatch!
    Keeps conv_state (st0, st1, st2) and weights (w0..w3) in VGPRs across all B tokens.
    Grid: (conv_dim/32, 1, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1:
      s[0:1]=conv_state[3*conv_dim], s[2:3]=conv_w[4*conv_dim], s[4:5]=qkvz_base,
      s[6:7]=conv_out_base, s8=conv_dim*4, s9=qkvz_stride_bytes, s10=B (>=1), s11=0, s12=wgid_x.
    VGPRS=1 (16: v0..v14), SGPRS=1 (16: s0..s14)."""
    a = Asm()
    a.s_lshl_b32(13, 12, IMM(7))           # s13 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 13, 1)               # v1 = c * 4
    a.v_add_nc_u32(2, 8, 1)                # v2 = off1
    a.v_add_nc_u32(3, 8, 2)                # v3 = off2
    a.v_add_nc_u32(4, 8, 3)                # v4 = off3
    # Load initial state (v5..v7) and 4 weights (v9..v12) ONCE
    a.global_load_dword(5, 1, 0)
    a.global_load_dword(6, 2, 0)
    a.global_load_dword(7, 3, 0)
    a.global_load_dword(9, 1, 2)
    a.global_load_dword(10, 2, 2)
    a.global_load_dword(11, 3, 2)
    a.global_load_dword(12, 4, 2)
    a.s_mov_b32(13, IMM(0))                # s13 = t = 0
    a.s_waitcnt(0)
    a.label("t_loop")
    a.global_load_dword(8, 1, 4)           # v8 = qkvz[t, c]
    a.s_waitcnt(0)
    a.v_mul_f32(13, V(5), 9)
    a.v_fmac_f32(13, V(6), 10)
    a.v_fmac_f32(13, V(7), 11)
    a.v_fmac_f32(13, V(8), 12)
    # Shift state in registers
    a.v_mov_b32(5, V(6))
    a.v_mov_b32(6, V(7))
    a.v_mov_b32(7, V(8))
    # SiLU(v13) using v14 temp (preserving v9..v12)
    a.v_mul_f32(14, LIT, 13, lit=0xBFB8AA3B)
    a.v_exp_f32(14, V(14))
    a.v_add_f32(14, LIT, 14, lit=0x3F800000)
    a.v_rcp_f32(14, V(14))
    a.v_mul_f32(13, V(13), 14)
    a.global_store_dword(1, 13, 6, glc=1)
    a.s_add_u32(4, 4, 9); a.s_addc_u32(5, 5, IMM(0))
    a.s_add_u32(6, 6, 8); a.s_addc_u32(7, 7, IMM(0))
    a.s_add_u32(13, 13, IMM(1))
    a.s_cmp_lt_u32(13, 10)
    a.s_cbranch_scc1("t_loop")
    # Write final conv_state back ONCE
    a.global_store_dword(1, 5, 0, glc=1)
    a.global_store_dword(2, 6, 0, glc=1)
    a.global_store_dword(3, 7, 0, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_gdn_step_batch_f32():
    """Batched Gated DeltaNet recurrent scan over B tokens in 1 dispatch (S_v=128, FP16 VRAM state).
    Loads 8 rows of FP16 state into FP32 VGPRs v[32..63] ONCE, runs all B steps in registers, and
    writes FP16 state back ONCE (eliminating B-1 state round-trips and inter-token dispatches).
    Grid: (H_v * 16, 1, 1), Local: (32, 1, 1).
    USER_SGPR=16, TGID_X_EN=1:
      s[0:1]=ssm_state[H_v*128*128], s[2:3]=conv_out_base, s[4:5]=ba_base,
      s[6:7]=meta(dt_bias[H_v]|ssm_a[H_v]), s[8:9]=out_base,
      s10=H_k-1, s11=H_v*4, s12=key_dim*4, s13=eps_f32, s14=q_scale_f32,
      s15=B | (ba_stride_dw << 16), s16=wgid_x.
    VGPRS=7 (64: v0..v63), SGPRS=5 (48: s0..s47)."""
    a = Asm()
    a.s_lshr_b32(17, 16, IMM(4))           # s17 = h = wgid_x >> 4
    a.s_and_b32(18, 16, IMM(15))           # s18 = blk = wgid_x & 15 (8 rows)
    a.s_and_b32(19, 17, 10)                # s19 = kh = h & (H_k - 1)
    a.s_and_b32(20, 15, LIT, lit=0xFFFF)   # s20 = B
    a.s_lshr_b32(21, 15, IMM(16))
    a.s_lshl_b32(21, 21, IMM(2))           # s21 = ba_stride_bytes
    a.s_lshl_b32(22, 11, IMM(7))           # s22 = out_stride_bytes = H_v * 512
    a.s_lshl_b32(23, 12, IMM(1))
    a.s_add_u32(23, 23, 22)                # s23 = conv_stride_bytes = 2*key_dim*4 + H_v*512
    # Load static dt_bias[h] -> s24, ssm_a[h] -> s25 ONCE (keep s34=h*4, s35=(H_v+h)*4 for ba_base)
    a.s_lshl_b32(34, 17, IMM(2))           # s34 = h * 4
    a.s_add_u32(35, 34, 11)                # s35 = (H_v + h) * 4
    a.s_load_dword(24, 6, 34)              # s24 = dt_bias[h]
    a.s_load_dword(25, 6, 35)              # s25 = ssm_a[h]
    # q_base = s[26:27], k_base = s[28:29]
    a.s_lshl_b32(30, 19, IMM(9))           # s30 = kh * 512
    a.s_add_u32(26, 2, 30); a.s_addc_u32(27, 3, IMM(0))
    a.s_add_u32(28, 26, 12); a.s_addc_u32(29, 27, IMM(0))
    # row0 = h * 128 + blk * 8; advance ssm_state, v_base (s[2:3]), out_base (s[8:9])
    a.s_lshl_b32(30, 17, IMM(7))
    a.s_lshl_b32(31, 18, IMM(3))
    a.s_add_u32(30, 30, 31)                # s30 = row0
    a.s_lshl_b32(31, 30, IMM(8))           # s31 = row0 * 256 (FP16 byte offset)
    a.s_add_u32(0, 0, 31); a.s_addc_u32(1, 1, IMM(0))
    a.s_lshl_b32(31, 30, IMM(2))           # s31 = row0 * 4
    a.s_lshl_b32(36, 12, IMM(1))           # s36 = 2 * key_dim * 4
    a.s_add_u32(36, 36, 31)
    a.s_add_u32(2, 2, 36); a.s_addc_u32(3, 3, IMM(0))
    a.s_add_u32(8, 8, 31); a.s_addc_u32(9, 9, IMM(0))
    # Load 8 rows of FP16 S ONCE into v[16..31], unpack to FP32 v[32..63]
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8 (FP16 dwordx2 offset)
    for i in range(8):
        a.global_load_dwordx2(16 + 2 * i, 1, 0, off=i * 256)
    a.s_waitcnt(0)
    for i in range(8):
        r0, r1 = 16 + 2 * i, 17 + 2 * i
        dst = 32 + 4 * i
        a.v_cvt_f32_f16(dst + 0, V(r0))
        a.v_lshrrev_b32(2, IMM(16), r0)
        a.v_cvt_f32_f16(dst + 1, V(2))
        a.v_cvt_f32_f16(dst + 2, V(r1))
        a.v_lshrrev_b32(3, IMM(16), r1)
        a.v_cvt_f32_f16(dst + 3, V(3))

    a.v_lshlrev_b32(1, IMM(4), 0)          # v1 = lane * 16 (q/k dwordx4 offset)
    a.v_mov_b32(14, IMM(0))                # v14 = 0 (out store offset)
    a.s_mov_b32(30, IMM(0))                # s30 = t = 0
    a.s_mov_b32(31, IMM(0))                # s31 = 0 (smem zero offset)

    a.label("t_loop")
    a.s_load_dword(32, 4, 34)              # s32 = ba[t, h]
    a.s_load_dword(33, 4, 35)              # s33 = ba[t, H_v + h]
    for i in range(8):
        a.s_load_dword(40 + i, 2, 31, off=i * 4)  # s[40..47] = v[t, h, blk*8 + 0..7]
    a.global_load_dwordx4(4, 1, 26)        # v[4..7]  = q[t, kh]
    a.global_load_dwordx4(8, 1, 28)        # v[8..11] = k[t, kh]
    a.s_waitcnt(0)

    # Interleaved L2-norm(q) and L2-norm(k)
    a.v_mul_f32(2, V(4), 4)
    a.v_mul_f32(3, V(8), 8)
    for k in (1, 2, 3):
        a.v_fmac_f32(2, V(4 + k), 4 + k)
        a.v_fmac_f32(3, V(8 + k), 8 + k)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(16, 2, xm)
        a.ds_swizzle_b32_xor(17, 3, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_add_f32(2, V(2), 16)
        a.v_add_f32(3, V(3), 17)
    a.v_add_f32(2, 13, 2); a.v_rsq_f32(2, V(2))
    a.v_add_f32(3, 13, 3); a.v_rsq_f32(3, V(3))
    for k in range(4):
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(8 + k, V(8 + k), 3)

    # v12 = beta = 1 / (1 + exp(-ba[t, h]))
    a.v_mov_b32(12, 32)
    a.v_mul_f32(12, LIT, 12, lit=0xBFB8AA3B)
    a.v_exp_f32(12, V(12))
    a.v_add_f32(12, LIT, 12, lit=0x3F800000)
    a.v_rcp_f32(12, V(12))
    # v13 = decay = exp(softplus(ba[t, H_v+h] + dt_bias[h]) * ssm_a[h])
    a.v_mov_b32(13, 33)
    a.v_add_f32(13, 24, 13)
    a.v_mul_f32(2, LIT, 13, lit=0x3FB8AA3B)
    a.v_exp_f32(3, V(2))
    a.v_add_f32(3, LIT, 3, lit=0x3F800000)
    a.v_log_f32(3, V(3))
    a.v_mov_b32(16, LIT, lit=f32_bits(20.0))
    a.v_cmp_gt_f32(V(13), 16)
    a.v_cndmask_b32(3, V(3), 2)
    a.v_mul_f32(13, 25, 3)
    a.v_exp_f32(13, V(13))

    # Pass 1: dot all 8 FP32 S rows with k -> v[16..23], 8-wide butterfly using v[24..31]
    for i in range(8):
        sb = 32 + 4 * i
        a.v_mul_f32(16 + i, V(sb + 0), 8)
        for k in (1, 2, 3):
            a.v_fmac_f32(16 + i, V(sb + k), 8 + k)
    for xm in (16, 8, 4, 2, 1):
        for i in range(8):
            a.ds_swizzle_b32_xor(24 + i, 16 + i, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for i in range(8):
            a.v_add_f32(16 + i, V(16 + i), 24 + i)

    # Pass 2: update S_new[i] = decay * S_old[i] + dj * k in v[32..63] and dot(S_new[i], q) -> v[24..31]
    for i in range(8):
        sb = 32 + 4 * i
        a.v_mul_f32(2, V(16 + i), 13)      # kv_mem = decay * dot(S_old, k)
        a.v_sub_f32(3, 40 + i, 2)
        a.v_mul_f32(3, V(3), 12)           # v3 = dj = (v_i - kv_mem) * beta
        for k in range(4):
            a.v_mul_f32(sb + k, V(sb + k), 13)
            a.v_fmac_f32(sb + k, V(3), 8 + k)
        a.v_mul_f32(24 + i, V(sb + 0), 4)
        for k in (1, 2, 3):
            a.v_fmac_f32(24 + i, V(sb + k), 4 + k)
    for xm in (16, 8, 4, 2, 1):
        for i in range(8):
            a.ds_swizzle_b32_xor(16 + i, 24 + i, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for i in range(8):
            a.v_add_f32(24 + i, V(24 + i), 16 + i)
    for i in range(8):
        a.v_mul_f32(24 + i, 14, 24 + i)    # out_i = dot(S_new, q) * q_scale
        a.global_store_dword(14, 24 + i, 8, off=i * 4, glc=1)

    # Advance all per-token pointers
    a.s_add_u32(26, 26, 23); a.s_addc_u32(27, 27, IMM(0))
    a.s_add_u32(28, 28, 23); a.s_addc_u32(29, 29, IMM(0))
    a.s_add_u32(2,  2,  23); a.s_addc_u32(3,  3,  IMM(0))
    a.s_add_u32(4,  4,  21); a.s_addc_u32(5,  5,  IMM(0))
    a.s_add_u32(8,  8,  22); a.s_addc_u32(9,  9,  IMM(0))
    a.s_add_u32(30, 30, IMM(1))
    a.s_cmp_lt_u32(30, 20)
    a.s_cbranch_scc1("t_loop")

    # Convert final 8 rows back to FP16 and store ONCE
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8
    for i in range(8):
        sb = 32 + 4 * i
        a.v_cvt_f16_f32(20, V(sb + 0))
        a.v_and_b32(20, LIT, 20, lit=0xFFFF)
        a.v_cvt_f16_f32(22, V(sb + 1))
        a.v_lshlrev_b32(22, IMM(16), 22)
        a.v_or_b32(20, V(20), 22)
        a.v_cvt_f16_f32(21, V(sb + 2))
        a.v_and_b32(21, LIT, 21, lit=0xFFFF)
        a.v_cvt_f16_f32(22, V(sb + 3))
        a.v_lshlrev_b32(22, IMM(16), 22)
        a.v_or_b32(21, V(21), 22)
        a.global_store_dwordx2(1, 20, 0, off=i * 256, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_gdn_norm_gate_batch_f32():
    """Batched per-head RMSNorm (S_v=128) * ssm_norm * sigmoid(z) across B tokens.
    Grid: (H_v, B, 1), Local: (32, 1, 1).
    USER_SGPR=10, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=gdn_out_base, s[2:3]=ssm_norm[128], s[4:5]=z_base, s6=eps_f32,
      s7=out_stride_bytes (H_v*512), s8=qkvz_stride_bytes (Mp_qkv*4), s9=0,
      s10=wgid_x (h), s11=wgid_y (t).
    VGPRS=1 (16: v0..v15), SGPRS=1 (16: s0..s14)."""
    a = Asm()
    a.s_lshl_b32(12, 10, IMM(9))           # s12 = h * 512
    a.s_mul_i32(13, 11, 7)                 # s13 = t * out_stride
    a.s_add_u32(13, 13, 12)
    a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(14, 11, 8)                 # s14 = t * qkvz_stride
    a.s_add_u32(14, 14, 12)
    a.s_add_u32(4, 4, 14); a.s_addc_u32(5, 5, IMM(0))
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.global_load_dwordx4(4, 1, 0)
    a.global_load_dwordx4(8, 1, 2)
    a.global_load_dwordx4(12, 1, 4)
    a.s_waitcnt(0)
    a.v_mul_f32(2, V(4), 4)
    for k in (5, 6, 7):
        a.v_fmac_f32(2, V(k), k)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(0)
        a.v_add_f32(2, V(2), 3)
    a.v_mul_f32(2, LIT, 2, lit=f32_bits(1.0 / 128.0))
    a.v_add_f32(2, 6, 2)
    a.v_rsq_f32(2, V(2))
    for k in range(4):
        a.v_mul_f32(3, LIT, 12 + k, lit=0xBFB8AA3B)
        a.v_exp_f32(3, V(3))
        a.v_add_f32(3, LIT, 3, lit=0x3F800000)
        a.v_rcp_f32(3, V(3))
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(4 + k, V(4 + k), 8 + k)
        a.v_mul_f32(4 + k, V(4 + k), 3)
    a.global_store_dwordx4(1, 4, 0, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_qsa_qk_norm_rope_kv_bf16_batch():
    """Batched Qwen4-Exp QSA QK-RMSNorm + partial NeoX RoPE (head_dim=256, rdim=64) + BF16 K/V store.
    Grid: (n_heads + n_kv_heads, B, 1), Local: (32, 1, 1).
    USER_SGPR=16, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=q_full_base, s[2:3]=k_in_base (v_in_base = k_in_base + s15),
      s[4:5]=qk_norm([q_norm(256)|k_norm(256)]), s[6:7]=rope_cs_pos0,
      s[8:9]=k_cache_pos0_bf16, s[10:11]=v_cache_pos0_bf16,
      s12=n_heads, s13=eps_f32, s14=kv_bytes (n_kv_heads*1024), s15=v_in_off_bytes (B_pad*kv_bytes),
      s16=wgid_x, s17=wgid_y (t).
    VGPRS=2 (24: v0..v22), SGPRS=2 (24: s0..s23)."""
    a = Asm()
    # Advance rope_cs += t * 256
    a.s_lshl_b32(22, 17, IMM(8))
    a.s_add_u32(6, 6, 22); a.s_addc_u32(7, 7, IMM(0))
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8
    a.v_lshlrev_b32(2, IMM(2), 0)          # v2 = lane * 4
    a.s_cmp_lt_u32(16, 12)                 # scc = (wgid_x < n_heads)
    a.s_cbranch_scc0("is_kv")
    # Q head: q_full += (t * n_heads + wgid_x) * 2048
    a.s_mul_i32(20, 17, 12)
    a.s_add_u32(20, 20, 16)
    a.s_lshl_b32(20, 20, IMM(11))
    a.s_add_u32(16, 0, 20); a.s_addc_u32(17, 1, IMM(0))
    a.s_mov_b32(18, 4);     a.s_mov_b32(19, 5)
    a.s_mov_b32(23, IMM(1))                # s23 = 1 (is_q flag)
    a.s_branch("do_norm")
    a.label("is_kv")
    # K head: kvh = wgid_x - n_heads; k_in += t * kv_bytes + kvh * 1024
    a.s_sub_u32(21, 16, 12)                # s21 = kvh
    a.s_mul_i32(22, 17, 14)                # s22 = t * kv_bytes
    a.s_lshl_b32(20, 21, IMM(10))          # s20 = kvh * 1024
    a.s_add_u32(20, 20, 22)
    a.s_add_u32(16, 2, 20); a.s_addc_u32(17, 3, IMM(0))
    a.s_add_u32(18, 4, LIT, lit=1024); a.s_addc_u32(19, 5, IMM(0))
    # Advance k_cache, v_cache += t * (kv_bytes / 2) + kvh * 512
    a.s_lshr_b32(20, 20, IMM(1))
    a.s_add_u32(8,  8,  20); a.s_addc_u32(9,  9,  IMM(0))
    a.s_add_u32(10, 10, 20); a.s_addc_u32(11, 11, IMM(0))
    a.s_mov_b32(23, IMM(0))                # s23 = 0 (is_kv)
    a.label("do_norm")
    for c in range(4):
        a.global_load_dwordx2(4 + c * 2, 1, 16, off=c * 256)
        a.global_load_dwordx2(12 + c * 2, 1, 18, off=c * 256)
    a.s_waitcnt(0)
    a.v_mul_f32(3, V(4), 4)
    for k in range(1, 8):
        a.v_fmac_f32(3, V(4 + k), 4 + k)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(20, 3, xm)
        a.s_waitcnt(0)
        a.v_add_f32(3, V(3), 20)
    a.v_mul_f32(3, LIT, 3, lit=f32_bits(1.0 / 256.0))
    a.v_add_f32(3, 13, 3)
    a.v_rsq_f32(3, V(3))
    for k in range(8):
        a.v_mul_f32(4 + k, V(4 + k), 3)
        a.v_mul_f32(4 + k, V(4 + k), 12 + k)
    a.v_and_b32(12, IMM(15), 0)
    a.v_lshlrev_b32(12, IMM(3), 12)
    a.global_load_dwordx2(14, 12, 6, off=0)
    a.global_load_dwordx2(16, 12, 6, off=128)
    a.ds_swizzle_b32_xor(18, 4, 16)
    a.ds_swizzle_b32_xor(19, 5, 16)
    a.s_waitcnt(0)
    a.v_mov_b32(3, IMM(16))
    a.v_cmp_lt_u32(V(0), 3)
    a.v_mul_f32(20, V(4), 14)
    a.v_mul_f32(21, V(18), 16)
    a.v_sub_f32(22, V(20), 21)
    a.v_add_f32(20, V(20), 21)
    a.v_cndmask_b32(4, V(20), 22)
    a.v_mul_f32(20, V(5), 15)
    a.v_mul_f32(21, V(19), 17)
    a.v_sub_f32(22, V(20), 21)
    a.v_add_f32(20, V(20), 21)
    a.v_cndmask_b32(5, V(20), 22)
    a.s_cmp_eq_u32(23, IMM(0))
    a.s_cbranch_scc1("store_kv")
    for c in range(4):
        a.global_store_dwordx2(1, 4 + c * 2, 16, off=c * 256, glc=1)
    a.s_endpgm()
    a.label("store_kv")
    # v_in_head = k_in_head + s15 (B_pad * kv_bytes)
    a.s_add_u32(16, 16, 15); a.s_addc_u32(17, 17, IMM(0))
    for c in range(4):
        a.global_load_dwordx2(12 + c * 2, 1, 16, off=c * 256)
    for c in range(4):
        a.v_lshrrev_b32(22, IMM(16), 4 + c * 2)
        a.v_and_b32(22, IMM(1), 22)
        a.v_add_nc_u32(20, LIT, 4 + c * 2, lit=0x7FFF)
        a.v_add_nc_u32(20, V(20), 22)
        a.v_lshrrev_b32(20, IMM(16), 20)
        a.v_lshrrev_b32(22, IMM(16), 5 + c * 2)
        a.v_and_b32(22, IMM(1), 22)
        a.v_add_nc_u32(21, LIT, 5 + c * 2, lit=0x7FFF)
        a.v_add_nc_u32(21, V(21), 22)
        a.v_and_b32(21, LIT, 21, lit=0xFFFF0000)
        a.v_or_b32(20, V(20), 21)
        a.global_store_dword(2, 20, 8, off=c * 128, glc=1)
    a.s_waitcnt(0)
    for c in range(4):
        a.v_lshrrev_b32(22, IMM(16), 12 + c * 2)
        a.v_and_b32(22, IMM(1), 22)
        a.v_add_nc_u32(20, LIT, 12 + c * 2, lit=0x7FFF)
        a.v_add_nc_u32(20, V(20), 22)
        a.v_lshrrev_b32(20, IMM(16), 20)
        a.v_lshrrev_b32(22, IMM(16), 13 + c * 2)
        a.v_and_b32(22, IMM(1), 22)
        a.v_add_nc_u32(21, LIT, 13 + c * 2, lit=0x7FFF)
        a.v_add_nc_u32(21, V(21), 22)
        a.v_and_b32(21, LIT, 21, lit=0xFFFF0000)
        a.v_or_b32(20, V(20), 21)
        a.global_store_dword(2, 20, 10, off=c * 128, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_qsa_flash_gqa_bf16_gate_batch():
    """Batched 4-Token-Unrolled Causal Online-Softmax BF16 FlashGQA + Sigmoid Gate (head_dim=256).
    Grid: (n_heads, B, 1), Local: (32, 1, 1). Token t attends causally to [0 .. pos0 + t].
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=q_full_base, s[2:3]=k_cache_bf16, s[4:5]=v_cache_bf16, s[6:7]=xb_out_base,
      s8=pos0, s9=kv_stride_bytes (kv_dim*2), s10=kv_mul_shift, s11=inv_sqrt_hd_f32,
      s12=q_full_stride_bytes (n_heads*2048), s13=xb_stride_bytes (n_heads*1024),
      s14=wgid_x (h), s15=wgid_y (t).
    VGPRS=5 (48: v0..v47), SGPRS=2 (24: s0..s17)."""
    a = Asm()
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8
    a.v_lshlrev_b32(2, IMM(2), 0)          # v2 = lane * 4
    # q_full += t * q_full_stride + h * 2048
    a.s_mul_i32(16, 15, 12)
    a.s_lshl_b32(17, 14, IMM(11))
    a.s_add_u32(16, 16, 17)
    a.s_add_u32(0, 0, 16); a.s_addc_u32(1, 1, IMM(0))
    # xb_out += t * xb_stride + h * 1024
    a.s_mul_i32(16, 15, 13)
    a.s_lshl_b32(17, 14, IMM(10))
    a.s_add_u32(16, 16, 17)
    a.s_add_u32(6, 6, 16); a.s_addc_u32(7, 7, IMM(0))
    # seq_len = pos0 + t + 1 -> s8
    a.s_add_u32(8, 8, 15)
    a.s_add_u32(8, 8, IMM(1))
    # k_cache, v_cache += (h >> kv_mul_shift) * 512
    a.s_lshr_b32(16, 14, 10)
    a.s_lshl_b32(16, 16, IMM(9))
    a.s_add_u32(2, 2, 16); a.s_addc_u32(3, 3, IMM(0))
    a.s_add_u32(4, 4, 16); a.s_addc_u32(5, 5, IMM(0))

    for c in range(4):
        a.global_load_dwordx2(4 + c * 2, 1, 0, off=c * 256)
    for k in range(8):
        a.v_mov_b32(12 + k, IMM(0))
    a.v_mov_b32(20, LIT, lit=f32_bits(-1e30))
    a.v_mov_b32(21, IMM(0))
    a.s_mov_b32(13, IMM(0))                # s13 = k_pos = 0
    a.s_waitcnt(0)

    a.label("t4_check")
    a.s_add_u32(15, 13, IMM(4))
    a.s_cmp_le_u32(15, 8)
    a.s_cbranch_scc0("t1_check")
    for u in range(4):
        for c in range(4):
            a.global_load_dword(24 + u * 4 + c, 2, 2, off=c * 128)
        a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    for u in range(4):
        b = 24 + u * 4
        a.v_lshlrev_b32(44, IMM(16), b)
        a.v_and_b32(45, LIT, b, lit=0xFFFF0000)
        a.v_mul_f32(40 + u, V(4), 44)
        a.v_fmac_f32(40 + u, V(5), 45)
        for c in range(1, 4):
            a.v_lshlrev_b32(44, IMM(16), b + c)
            a.v_and_b32(45, LIT, b + c, lit=0xFFFF0000)
            a.v_fmac_f32(40 + u, V(4 + c * 2), 44)
            a.v_fmac_f32(40 + u, V(5 + c * 2), 45)
    for xm in (16, 8, 4, 2, 1):
        for u in range(4):
            a.ds_swizzle_b32_xor(44 + u, 40 + u, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for u in range(4):
            a.v_add_f32(40 + u, V(40 + u), 44 + u)
    for u in range(4):
        a.v_mul_f32(40 + u, 11, 40 + u)
    for u in range(4):
        for c in range(4):
            a.global_load_dword(24 + u * 4 + c, 2, 4, off=c * 128)
        a.s_add_u32(4, 4, 9); a.s_addc_u32(5, 5, IMM(0))
    a.v_max_f32(44, V(20), 40)
    for u in (1, 2, 3):
        a.v_max_f32(44, V(44), 40 + u)
    a.v_sub_f32(45, V(20), 44)
    a.v_mul_f32(45, LIT, 45, lit=0x3FB8AA3B)
    a.v_exp_f32(45, V(45))
    a.v_mul_f32(21, V(21), 45)
    for u in range(4):
        a.v_sub_f32(40 + u, V(40 + u), 44)
        a.v_mul_f32(40 + u, LIT, 40 + u, lit=0x3FB8AA3B)
        a.v_exp_f32(40 + u, V(40 + u))
        a.v_add_f32(21, V(21), 40 + u)
    a.v_mov_b32(20, V(44))
    for k in range(8):
        a.v_mul_f32(12 + k, V(12 + k), 45)
    a.s_waitcnt(0)
    for u in range(4):
        b = 24 + u * 4
        for c in range(4):
            a.v_lshlrev_b32(44, IMM(16), b + c)
            a.v_and_b32(45, LIT, b + c, lit=0xFFFF0000)
            a.v_fmac_f32(12 + c * 2, V(40 + u), 44)
            a.v_fmac_f32(13 + c * 2, V(40 + u), 45)
    a.s_add_u32(13, 13, IMM(4))
    a.s_branch("t4_check")

    a.label("t1_check")
    a.s_cmp_lt_u32(13, 8)
    a.s_cbranch_scc0("done")
    a.label("t_loop")
    for c in range(4):
        a.global_load_dword(22 + c, 2, 2, off=c * 128)
    a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    a.v_lshlrev_b32(27, IMM(16), 22)
    a.v_and_b32(28, LIT, 22, lit=0xFFFF0000)
    a.v_mul_f32(26, V(4), 27)
    a.v_fmac_f32(26, V(5), 28)
    for c in range(1, 4):
        a.v_lshlrev_b32(27, IMM(16), 22 + c)
        a.v_and_b32(28, LIT, 22 + c, lit=0xFFFF0000)
        a.v_fmac_f32(26, V(4 + c * 2), 27)
        a.v_fmac_f32(26, V(5 + c * 2), 28)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(27, 26, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_add_f32(26, V(26), 27)
    a.v_mul_f32(26, 11, 26)
    for c in range(4):
        a.global_load_dword(22 + c, 2, 4, off=c * 128)
    a.s_add_u32(4, 4, 9); a.s_addc_u32(5, 5, IMM(0))
    a.v_max_f32(29, V(20), 26)
    a.v_sub_f32(30, V(20), 29)
    a.v_mul_f32(30, LIT, 30, lit=0x3FB8AA3B)
    a.v_exp_f32(30, V(30))
    a.v_sub_f32(31, V(26), 29)
    a.v_mul_f32(31, LIT, 31, lit=0x3FB8AA3B)
    a.v_exp_f32(31, V(31))
    a.v_mul_f32(21, V(21), 30)
    a.v_add_f32(21, V(21), 31)
    a.v_mov_b32(20, V(29))
    for k in range(8):
        a.v_mul_f32(12 + k, V(12 + k), 30)
    a.s_waitcnt(0)
    for c in range(4):
        a.v_lshlrev_b32(27, IMM(16), 22 + c)
        a.v_and_b32(28, LIT, 22 + c, lit=0xFFFF0000)
        a.v_fmac_f32(12 + c * 2, V(31), 27)
        a.v_fmac_f32(13 + c * 2, V(31), 28)
    a.s_add_u32(13, 13, IMM(1))
    a.s_cmp_lt_u32(13, 8)
    a.s_cbranch_scc1("t_loop")

    a.label("done")
    a.s_add_u32(0, 0, LIT, lit=1024); a.s_addc_u32(1, 1, IMM(0))
    for c in range(4):
        a.global_load_dwordx2(22 + c * 2, 1, 0, off=c * 256)
    a.v_rcp_f32(21, V(21))
    a.s_waitcnt(0)
    for k in range(8):
        a.v_mul_f32(30, LIT, 22 + k, lit=0xBFB8AA3B)
        a.v_exp_f32(30, V(30))
        a.v_add_f32(30, LIT, 30, lit=0x3F800000)
        a.v_rcp_f32(30, V(30))
        a.v_mul_f32(12 + k, V(12 + k), 21)
        a.v_mul_f32(12 + k, V(12 + k), 30)
    for c in range(4):
        a.global_store_dwordx2(1, 12 + c * 2, 6, off=c * 256, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_moe_gather_f32():
    """Gather token rows into expert-grouped contiguous buffer: X_e[slot, i] = X[gather_tok[slot], i].
    Grid: (D/32, S_tot, 1), Local: (32, 1, 1).
    USER_SGPR=8, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=X_base, s[2:3]=X_e_base, s[4:5]=gather_tok_u32, s6=D*4, s7=0,
      s8=wgid_x, s9=wgid_y (slot).
    VGPRS=0 (8: v0..v2), SGPRS=1 (16: s0..s13)."""
    a = Asm()
    a.s_lshl_b32(10, 9, IMM(2))            # s10 = slot * 4
    a.s_load_dword(11, 4, 10)              # s11 = tok = gather_tok[slot]
    a.s_mul_i32(12, 9, 6)                  # s12 = slot * D * 4
    a.s_add_u32(2, 2, 12); a.s_addc_u32(3, 3, IMM(0))
    a.s_lshl_b32(13, 8, IMM(7))            # s13 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 13, 1)               # v1 = i * 4
    a.s_waitcnt(0)
    a.s_mul_i32(10, 11, 6)                 # s10 = tok * D * 4
    a.s_add_u32(0, 0, 10); a.s_addc_u32(1, 1, IMM(0))
    a.global_load_dword(2, 1, 0)
    a.s_waitcnt(0)
    a.global_store_dword(1, 2, 2, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_moe_scatter_add_f32():
    """Weighted expert scatter-add + optional scaled shared expert:
    Out[t, i] = (sh_out ? sh_wts[t] * sh_out[t, i] : 0) + sum_{k<K_max, slot!=~0u} wts[t,k] * O_e[slot, i].
    Grid: (D/32, B, 1), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=O_e_base, s[2:3]=sh_out_base (0 if none), s[4:5]=slots_u32[B, K_max],
      s[6:7]=wts_f32[B, K_max], s[8:9]=sh_wts_f32[B], s[10:11]=Out_base,
      s12=D*4, s13=K_max, s14=wgid_x, s15=wgid_y (t).
    VGPRS=0 (8: v0..v3), SGPRS=2 (24: s0..s23)."""
    a = Asm()
    a.s_lshl_b32(16, 14, IMM(7))           # s16 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 16, 1)               # v1 = i * 4
    a.s_mul_i32(16, 15, 12)                # s16 = t * D * 4
    a.s_add_u32(10, 10, 16); a.s_addc_u32(11, 11, IMM(0))
    a.v_mov_b32(2, IMM(0))                 # v2 = acc = 0.0
    # Optional shared expert if sh_out_base (s[2:3]) != 0
    a.s_cmp_eq_u32(2, IMM(0))
    a.s_cbranch_scc0("do_sh")
    a.s_cmp_eq_u32(3, IMM(0))
    a.s_cbranch_scc1("no_sh")
    a.label("do_sh")
    a.s_add_u32(2, 2, 16); a.s_addc_u32(3, 3, IMM(0))
    a.s_lshl_b32(17, 15, IMM(2))           # s17 = t * 4
    a.s_load_dword(18, 8, 17)              # s18 = sh_wts[t]
    a.global_load_dword(3, 1, 2)           # v3 = sh_out[t, i]
    a.s_waitcnt(0)
    a.v_fmac_f32(2, 18, 3)
    a.label("no_sh")
    a.s_cmp_eq_u32(13, IMM(0))
    a.s_cbranch_scc1("done")
    a.s_mul_i32(16, 15, 13)
    a.s_lshl_b32(16, 16, IMM(2))           # s16 = t * K_max * 4
    a.s_mov_b32(17, IMM(0))                # s17 = k = 0
    a.label("k_loop")
    a.s_load_dword(18, 4, 16)              # s18 = slot
    a.s_load_dword(19, 6, 16)              # s19 = wt
    a.s_waitcnt(0)
    a.s_cmp_eq_u32(18, LIT, lit=0xFFFFFFFF)
    a.s_cbranch_scc1("skip_k")
    a.s_mul_i32(20, 18, 12)                # s20 = slot * D * 4
    a.s_add_u32(22, 0, 20); a.s_addc_u32(23, 1, IMM(0))
    a.global_load_dword(3, 1, 22)
    a.s_waitcnt(0)
    a.v_fmac_f32(2, 19, 3)
    a.label("skip_k")
    a.s_add_u32(16, 16, IMM(4))
    a.s_add_u32(17, 17, IMM(1))
    a.s_cmp_lt_u32(17, 13)
    a.s_cbranch_scc1("k_loop")
    a.label("done")
    a.global_store_dword(1, 2, 10, glc=1)
    a.s_endpgm()
    return a.resolve()

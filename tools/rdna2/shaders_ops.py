"""Shaders: normalization, rotary embedding, attention, argmax, additions."""

from .asm import Asm, IMM, LIT, V, f32_bits, waitcnt_imm


def build_splitk_reduce_f32():
    """Split-K Reduction: dst[m] = sum_{s=0..S-1} src[s*M + m], issuing up to 8 loads per wait.
       USER_SGPR=6, TGID_X_EN=1: s[0:1]=src, s[2:3]=dst, s4=S, s5=M*4, s6=wgid_x.
       VGPRS=1 (16: v0..v10), SGPRS=1 (16: s0..s7)."""
    a = Asm()
    nb = 8
    a.s_lshl_b32(7, 6, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 7, 1)
    a.v_mov_b32(2, IMM(0))
    a.s_mov_b32(7, 4)                      # s7 = partials remaining
    a.label("grp")
    a.s_cmp_eq_u32(7, IMM(0))
    a.s_cbranch_scc1("done")
    for k in range(nb):
        a.s_cmp_le_u32(7, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.global_load_dword(3 + k, 1, 0)
        a.s_add_u32(0, 0, 5); a.s_addc_u32(1, 1, IMM(0))
    a.label("ld_end")
    a.s_waitcnt(0)
    for k in range(nb):
        a.s_cmp_le_u32(7, IMM(k))
        a.s_cbranch_scc1("acc_end")
        a.v_add_f32(2, V(2), 3 + k)
    a.label("acc_end")
    a.s_cmp_le_u32(7, IMM(nb))
    a.s_cbranch_scc1("done")
    a.s_sub_u32(7, 7, IMM(nb))
    a.s_branch("grp")
    a.label("done")
    a.global_store_dword(1, 2, 2, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_swiglu_f32():
    """SwiGLU: gate[i] = (gate[i] / (1 + exp(-gate[i]))) * up[i] (19 dw).
       USER_SGPR=4, TGID_X_EN=1: s[0:1]=gate, s[2:3]=up, s4=wgid_x. VGPRS=0, SGPRS=0."""
    a = Asm()
    a.s_lshl_b32(5, 4, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 5, 1)
    a.global_load_dword(2, 1, 0)
    a.global_load_dword(3, 1, 2)
    a.s_waitcnt(0)
    a.v_mul_f32(4, LIT, 2, lit=0xBFB8AA3B)
    a.v_exp_f32(4, V(4))
    a.v_add_f32(4, LIT, 4, lit=0x3F800000)
    a.v_rcp_f32(4, V(4))
    a.v_mul_f32(2, V(2), 4)
    a.v_mul_f32(2, V(2), 3)
    a.global_store_dword(1, 2, 0, glc=1)
    a.s_endpgm()
    return a.resolve()

# ----------------------------------------------------------------- New Stage 5 Shaders

def build_add_f32():
    """dst[i] += src[i]. USER_SGPR=4, TGID_X_EN=1, s[0:1]=dst, s[2:3]=src, s4=wgid_x. VGPRS=0(8), SGPRS=0(8)."""
    a = Asm()
    a.s_lshl_b32(5, 4, IMM(7))             # s5 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)          # v1 = tid * 4
    a.v_add_nc_u32(1, 5, 1)                # v1 = byte offset
    a.global_load_dword(2, 1, 0)           # v2 = dst[i]
    a.global_load_dword(3, 1, 2)           # v3 = src[i]
    a.s_waitcnt(0)
    a.v_add_f32(2, V(2), 3)                # v2 = dst[i] + src[i]
    a.global_store_dword(1, 2, 0, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_copy_f32():
    """dst[i] = src[i]. USER_SGPR=4, TGID_X_EN=1, s[0:1]=dst, s[2:3]=src, s4=wgid_x. VGPRS=0(8), SGPRS=0(8)."""
    a = Asm()
    a.s_lshl_b32(5, 4, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 5, 1)
    a.global_load_dword(2, 1, 2)
    a.s_waitcnt(0)
    a.global_store_dword(1, 2, 0, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_rmsnorm_f32():
    """Wave32 dwordx4 RMSNorm: out[i] = x[i] * rsqrt(mean(x^2) + eps) * w[i] (1 workgroup of 32 lanes).
       USER_SGPR=8, TGID_X_EN=0: s[0:1]=x, s[2:3]=w, s[4:5]=out, s6=N (mult of 128), s7=eps (f32 bits).
       VGPRS=1 (16: v0..v11), SGPRS=1 (16: s0..s9)."""
    a = Asm()
    a.s_mov_b32(9, LIT, lit=512)           # s9 = 512 bytes/iter (128 floats)
    a.v_mov_b32(2, IMM(0))                 # v2 = sum(x^2) = 0
    a.v_lshlrev_b32(1, IMM(4), 0)          # v1 = byte offset = tid * 16 (4 floats/lane)
    a.s_mov_b32(8, IMM(0))                 # s8 = base = 0
    a.label("sum_loop")
    a.global_load_dwordx4(4, 1, 0)         # v[4:7] = x[i..i+3]
    a.s_waitcnt(0)
    a.v_fmac_f32(2, V(4), 4)
    a.v_fmac_f32(2, V(5), 5)
    a.v_fmac_f32(2, V(6), 6)
    a.v_fmac_f32(2, V(7), 7)
    a.v_add_nc_u32(1, 9, 1)                # byte_off += 512
    a.s_add_u32(8, 8, LIT, lit=128)        # base += 128
    a.s_cmp_lt_u32(8, 6)
    a.s_cbranch_scc1("sum_loop")
    # Wave32 butterfly sum of v2 into all 32 lanes
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(0)
        a.v_add_f32(2, V(2), 3)
    # v2 = rsqrt(ss / N + eps)
    a.v_cvt_f32_u32(3, 6)                  # v3 = float(N)
    a.v_rcp_f32(3, V(3))                   # v3 = 1.0f / N
    a.v_mul_f32(2, V(2), 3)                # v2 = ss / N
    a.v_add_f32(2, 7, 2)                   # v2 = ss / N + eps
    a.v_rsq_f32(2, V(2))                   # v2 = inv
    # Pass 2: out[i..i+3] = x[i..i+3] * inv * w[i..i+3]
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(8, IMM(0))
    a.label("norm_loop")
    a.global_load_dwordx4(4, 1, 0)         # v[4:7] = x
    a.global_load_dwordx4(8, 1, 2)         # v[8:11] = w
    a.s_waitcnt(0)
    for k in range(4):
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(4 + k, V(4 + k), 8 + k)
    a.global_store_dwordx4(1, 4, 4, glc=1)
    a.v_add_nc_u32(1, 9, 1)
    a.s_add_u32(8, 8, LIT, lit=128)
    a.s_cmp_lt_u32(8, 6)
    a.s_cbranch_scc1("norm_loop")
    a.s_endpgm()
    return a.resolve()

def build_add_rmsnorm_f32():
    """Fused Residual Add + dwordx4 RMSNorm: x[i] += y[i]; out[i] = rmsnorm(x, w)[i].
       Eliminates separate residual add dispatch + CS_PARTIAL_FLUSH barrier (56 barriers/token saved!).
       USER_SGPR=10, TGID_X_EN=0: s[0:1]=x (in/out), s[2:3]=y, s[4:5]=w, s[6:7]=out,
       s8=N (mult of 128), s9=eps (f32 bits). VGPRS=1 (16: v0..v11), SGPRS=1 (16: s0..s11)."""
    a = Asm()
    a.s_mov_b32(11, LIT, lit=512)          # s11 = 512 bytes/iter (128 floats)
    a.v_mov_b32(2, IMM(0))                 # v2 = sum(x_new^2) = 0
    a.v_lshlrev_b32(1, IMM(4), 0)          # v1 = byte offset = tid * 16
    a.s_mov_b32(10, IMM(0))                # s10 = base = 0
    a.label("add_sum_loop")
    a.global_load_dwordx4(4, 1, 0)         # v[4:7] = x
    a.global_load_dwordx4(8, 1, 2)         # v[8:11] = y
    a.s_waitcnt(0)
    for k in range(4):
        a.v_add_f32(4 + k, V(4 + k), 8 + k)
        a.v_fmac_f32(2, V(4 + k), 4 + k)
    a.global_store_dwordx4(1, 4, 0, glc=1) # x[i..i+3] = x_new
    a.v_add_nc_u32(1, 11, 1)
    a.s_add_u32(10, 10, LIT, lit=128)
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc1("add_sum_loop")
    a.s_waitcnt(0)                         # ensure all stores visible before Pass 2 reads x_new
    # Wave32 butterfly sum of v2
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(0)
        a.v_add_f32(2, V(2), 3)
    # v2 = rsqrt(ss / N + eps)
    a.v_cvt_f32_u32(3, 8)
    a.v_rcp_f32(3, V(3))
    a.v_mul_f32(2, V(2), 3)
    a.v_add_f32(2, 9, 2)
    a.v_rsq_f32(2, V(2))
    # Pass 2: out = x_new * inv * w
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(10, IMM(0))
    a.label("norm_loop")
    a.global_load_dwordx4(4, 1, 0)         # x_new (hot in L0/L1!)
    a.global_load_dwordx4(8, 1, 4)         # w
    a.s_waitcnt(0)
    for k in range(4):
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(4 + k, V(4 + k), 8 + k)
    a.global_store_dwordx4(1, 4, 6, glc=1) # out
    a.v_add_nc_u32(1, 11, 1)
    a.s_add_u32(10, 10, LIT, lit=128)
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc1("norm_loop")
    a.s_endpgm()
    return a.resolve()

def build_rope_neox_f32():
    """NeoX RoPE with separate in_va / out_va (allows in-place Q or fused K -> k_cache[pos]!).
       USER_SGPR=10, TGID_X_EN=1: s[0:1]=in_vec, s[2:3]=out_vec, s[4:5]=cos_row, s[6:7]=sin_row,
       s8=head_dim_bytes, s9=half (in floats, e.g. 64), s10=wgid_x (head index h).
       VGPRS=1 (16: v0..v9), SGPRS=1 (16: s0..s13)."""
    a = Asm()
    a.s_mul_i32(11, 10, 8)                 # s11 = h * head_dim_bytes
    a.s_lshl_b32(12, 9, IMM(2))            # s12 = half_bytes
    a.v_mov_b32(1, V(0))                   # v1 = i = tid
    a.s_mov_b32(13, IMM(0))                # s13 = base = 0
    a.label("loop")
    a.v_lshlrev_b32(2, IMM(2), 1)          # v2 = cs_off = i * 4
    a.v_add_nc_u32(3, 11, 2)               # v3 = off0 = h*hd_bytes + i*4
    a.v_add_nc_u32(4, 12, 3)               # v4 = off1 = off0 + half_bytes
    a.global_load_dword(5, 3, 0)           # v5 = x0 (from in_vec)
    a.global_load_dword(6, 4, 0)           # v6 = x1 (from in_vec)
    a.global_load_dword(7, 2, 4)           # v7 = c
    a.global_load_dword(8, 2, 6)           # v8 = s
    a.s_waitcnt(0)
    a.v_mul_f32(9, V(5), 7)                # v9 = x0*c
    a.v_mul_f32(2, V(6), 8)                # v2 = x1*s
    a.v_sub_f32(9, V(9), 2)                # v9 = y0
    a.v_mul_f32(5, V(5), 8)                # v5 = x0*s
    a.v_fmac_f32(5, V(6), 7)               # v5 = y1
    a.global_store_dword(3, 9, 2, glc=1)   # out_vec[off0] = y0
    a.global_store_dword(4, 5, 2, glc=1)   # out_vec[off1] = y1
    a.v_add_nc_u32(1, IMM(32), 1)
    a.s_add_u32(13, 13, IMM(32))
    a.s_cmp_lt_u32(13, 9)
    a.s_cbranch_scc1("loop")
    a.s_endpgm()
    return a.resolve()

def build_flash_gqa_f32():
    """Single-Pass 4-Token-Unrolled Online-Softmax Flash-GQA Attention in VRAM for head_dim=128.
       Issues 4 K + 4 V dwordx4 loads per iteration with 1 interleaved 5-step reduction and 1 O rescale.
       Grid: (n_kv_heads, kv_mul, 1), Local: (32, 1, 1).
       USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1:
         s[0:1]=Q, s[2:3]=K_cache, s[4:5]=V_cache, s[6:7]=Out,
         s8=seq_len (pos+1), s9=kv_stride_bytes (kv_dim*4), s10=kv_mul, s11=inv_sqrt_hd (f32),
         s12=wgid_x (kvh), s13=wgid_y (sub_h).
       VGPRS=6 (56: v0..v55), SGPRS=2 (24: s0..s20)."""
    a = Asm()
    a.s_mul_i32(14, 12, 10)
    a.s_add_u32(14, 14, 13)
    a.s_lshl_b32(14, 14, IMM(9))
    a.s_lshl_b32(15, 12, IMM(9))
    a.v_lshlrev_b32(3, IMM(4), 0)
    a.v_add_nc_u32(1, 14, 3)               # v1 = q_off = h*512 + tid*16
    a.v_add_nc_u32(2, 15, 3)               # v2 = kv_off = kvh*512 + tid*16
    a.global_load_dwordx4(4, 1, 0)         # v[4:7] = q[h, tid*4 .. +3]
    for k in range(4):
        a.v_mov_b32(8 + k, IMM(0))         # v[8:11] = out[0..3] = 0
    a.v_mov_b32(12, LIT, lit=f32_bits(-1e20))  # v12 = m
    a.v_mov_b32(13, IMM(0))                    # v13 = l
    a.s_mov_b32(16, 2); a.s_mov_b32(17, 3)     # K ptr
    a.s_mov_b32(18, 4); a.s_mov_b32(19, 5)     # V ptr
    a.s_mov_b32(14, IMM(0))                    # t = 0
    a.s_waitcnt(0)

    # 4-token unrolled main loop: v[16..31] = K0..K3, v[32..47] = V0..V3, v[48..51] = s0..s3, v[52..55] = tmp
    a.label("t4_check")
    a.s_add_u32(20, 14, IMM(4))
    a.s_cmp_le_u32(20, 8)
    a.s_cbranch_scc0("t1_check")
    for u in range(4):
        a.global_load_dwordx4(16 + u * 4, 2, 16)
        a.s_add_u32(16, 16, 9); a.s_addc_u32(17, 17, IMM(0))
    for u in range(4):
        a.global_load_dwordx4(32 + u * 4, 2, 18)
        a.s_add_u32(18, 18, 9); a.s_addc_u32(19, 19, IMM(0))
    a.s_waitcnt(waitcnt_imm(vmcnt=4))      # K0..K3 ready; V0..V3 stay in flight during dot+softmax
    for u in range(4):
        a.v_mul_f32(48 + u, V(4), 16 + u * 4)
        for k in (1, 2, 3):
            a.v_fmac_f32(48 + u, V(4 + k), 16 + u * 4 + k)
    for xm in (16, 8, 4, 2, 1):
        for u in range(4):
            a.ds_swizzle_b32_xor(52 + u, 48 + u, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for u in range(4):
            a.v_add_f32(48 + u, V(48 + u), 52 + u)
    for u in range(4):
        a.v_mul_f32(48 + u, 11, 48 + u)    # s_u = dot * inv_sqrt_hd
    a.v_max_f32(52, V(12), 48)
    for u in (1, 2, 3):
        a.v_max_f32(52, V(52), 48 + u)     # v52 = m_new
    a.v_sub_f32(53, V(12), 52)
    a.v_mul_f32(53, LIT, 53, lit=0x3FB8AA3B)
    a.v_exp_f32(53, V(53))                 # v53 = alpha
    a.v_mul_f32(13, V(13), 53)
    for u in range(4):
        a.v_sub_f32(48 + u, V(48 + u), 52)
        a.v_mul_f32(48 + u, LIT, 48 + u, lit=0x3FB8AA3B)
        a.v_exp_f32(48 + u, V(48 + u))     # p_u
        a.v_add_f32(13, V(13), 48 + u)
    a.v_mov_b32(12, V(52))
    for k in range(4):
        a.v_mul_f32(8 + k, V(8 + k), 53)   # O *= alpha
    a.s_waitcnt(0)                         # V0..V3 ready
    for u in range(4):
        for k in range(4):
            a.v_fmac_f32(8 + k, V(48 + u), 32 + u * 4 + k)
    a.s_add_u32(14, 14, IMM(4))
    a.s_branch("t4_check")

    # Tail 0..3 tokens
    a.label("t1_check")
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("done")
    a.label("t_loop")
    a.global_load_dwordx4(16, 2, 16)
    a.global_load_dwordx4(20, 2, 18)
    a.s_waitcnt(waitcnt_imm(vmcnt=1))      # K ready; V stays in flight
    a.v_mul_f32(14, V(4), 16)
    for k in (1, 2, 3):
        a.v_fmac_f32(14, V(4 + k), 16 + k)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(15, 14, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_add_f32(14, V(14), 15)
    a.v_mul_f32(14, 11, 14)
    a.v_max_f32(15, V(12), 14)
    a.v_sub_f32(24, V(12), 15)
    a.v_mul_f32(24, LIT, 24, lit=0x3FB8AA3B)
    a.v_exp_f32(24, V(24))
    a.v_sub_f32(25, V(14), 15)
    a.v_mul_f32(25, LIT, 25, lit=0x3FB8AA3B)
    a.v_exp_f32(25, V(25))
    a.v_mul_f32(13, V(13), 24)
    a.v_add_f32(13, V(13), 25)
    a.v_mov_b32(12, V(15))
    for k in range(4):
        a.v_mul_f32(8 + k, V(8 + k), 24)
    a.s_waitcnt(0)                         # V ready
    for k in range(4):
        a.v_fmac_f32(8 + k, V(25), 20 + k)
    a.s_add_u32(16, 16, 9); a.s_addc_u32(17, 17, IMM(0))
    a.s_add_u32(18, 18, 9); a.s_addc_u32(19, 19, IMM(0))
    a.s_add_u32(14, 14, IMM(1))
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc1("t_loop")

    a.label("done")
    a.v_rcp_f32(13, V(13))
    for k in range(4):
        a.v_mul_f32(8 + k, V(8 + k), 13)
    a.global_store_dwordx4(1, 8, 6, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_argmax_p1_f32():
    """Stage-1 Parallel Argmax across 128 workgroups: scans V_pad (mult of 4096) with stride 4096
       (4 loads in flight per iteration) -> writes 128 partial (val, idx) into tmp_vals[wg], tmp_idxs[wg].
       Uses exact lowest-index tie-breaking matching CPU scan order.
       USER_SGPR=8, TGID_X_EN=1: s[0:1]=logits, s[2:3]=tmp_vals, s[4:5]=tmp_idxs,
       s6=V_pad (mult of 4096), s7=4096 (stride), s8=wgid_x. VGPRS=1 (16: v0..v15), SGPRS=1 (16: s0..s11)."""
    a = Asm()
    a.s_lshl_b32(9, 8, IMM(5))             # s9 = wgid_x * 32
    a.v_add_nc_u32(1, 9, 0)                # v1 = idx = wgid_x*32 + tid
    a.v_mov_b32(2, LIT, lit=f32_bits(-1e30)) # v2 = best_val
    a.v_mov_b32(3, IMM(0))                 # v3 = best_idx
    a.s_mov_b32(10, IMM(0))                # s10 = base = 0
    a.s_lshl_b32(11, 7, IMM(2))            # s11 = 4 * stride (16384)
    # 4-load unrolled main loop: v[8..11] = 4 indices, v[12..15] = 4 logits
    a.label("loop4_check")
    a.s_add_u32(9, 10, 11)
    a.s_cmp_le_u32(9, 6)
    a.s_cbranch_scc0("loop1_check")
    for u in range(4):
        if u == 0:
            a.v_mov_b32(8, V(1))
        else:
            a.v_add_nc_u32(8 + u, 7, 8 + u - 1)
        a.v_lshlrev_b32(4, IMM(2), 8 + u)
        a.global_load_dword(12 + u, 4, 0)
    a.s_waitcnt(0)
    for u in range(4):                     # ascending idx order: strict '>' preserves lowest index on ties
        a.v_cmp_gt_f32(V(12 + u), 2)
        a.v_cndmask_b32(2, V(2), 12 + u)
        a.v_cndmask_b32(3, V(3), 8 + u)
    a.v_add_nc_u32(1, 11, 1)
    a.s_add_u32(10, 10, 11)
    a.s_branch("loop4_check")

    a.label("loop1_check")
    a.s_cmp_lt_u32(10, 6)
    a.s_cbranch_scc0("reduce")
    a.label("loop")
    a.v_lshlrev_b32(4, IMM(2), 1)
    a.global_load_dword(5, 4, 0)
    a.s_waitcnt(0)
    a.v_cmp_gt_f32(V(5), 2)
    a.v_cndmask_b32(2, V(2), 5)
    a.v_cndmask_b32(3, V(3), 1)
    a.v_add_nc_u32(1, 7, 1)
    a.s_add_u32(10, 10, 7)
    a.s_cmp_lt_u32(10, 6)
    a.s_cbranch_scc1("loop")

    a.label("reduce")
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(5, 2, xm)
        a.ds_swizzle_b32_xor(6, 3, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        # Tie-breaking: if v5 == v2 and v6 < v3, take v6; if v5 > v2, take (v5, v6)
        a.v_cmp_lt_u32(V(6), 3)
        a.v_cndmask_b32(7, V(3), 6)
        a.v_cmp_eq_u32(V(5), 2)
        a.v_cndmask_b32(3, V(3), 7)
        a.v_cmp_gt_f32(V(5), 2)
        a.v_cndmask_b32(2, V(2), 5)
        a.v_cndmask_b32(3, V(3), 6)
    a.s_lshl_b32(9, 8, IMM(2))
    a.v_mov_b32(4, 9)
    a.global_store_dword(4, 2, 2, glc=1)
    a.global_store_dword(4, 3, 4, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_argmax_p2_f32():
    """Stage-2 Final Argmax (1 wave of 32 lanes over 128 partial (val, idx) -> 4 iters) with exact lowest-index tie-breaking.
       USER_SGPR=8, TGID_X_EN=0: s[0:1]=tmp_vals, s[2:3]=tmp_idxs, s[4:5]=out_u32,
       s6=num_partials (128, mult of 32), s7=0. VGPRS=0 (8: v0..v7), SGPRS=1 (16: s0..s8)."""
    a = Asm()
    a.v_mov_b32(1, V(0))                   # v1 = i = tid
    a.v_mov_b32(2, LIT, lit=f32_bits(-1e30))
    a.v_mov_b32(3, IMM(0))
    a.s_mov_b32(8, IMM(0))                 # s8 = base = 0
    a.label("loop")
    a.v_lshlrev_b32(4, IMM(2), 1)
    a.global_load_dword(5, 4, 0)           # tmp_vals[i]
    a.global_load_dword(6, 4, 2)           # tmp_idxs[i]
    a.s_waitcnt(0)
    a.v_cmp_lt_u32(V(6), 3)
    a.v_cndmask_b32(7, V(3), 6)
    a.v_cmp_eq_u32(V(5), 2)
    a.v_cndmask_b32(3, V(3), 7)
    a.v_cmp_gt_f32(V(5), 2)
    a.v_cndmask_b32(2, V(2), 5)
    a.v_cndmask_b32(3, V(3), 6)
    a.v_add_nc_u32(1, IMM(32), 1)
    a.s_add_u32(8, 8, IMM(32))
    a.s_cmp_lt_u32(8, 6)
    a.s_cbranch_scc1("loop")
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(5, 2, xm)
        a.ds_swizzle_b32_xor(6, 3, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_cmp_lt_u32(V(6), 3)
        a.v_cndmask_b32(7, V(3), 6)
        a.v_cmp_eq_u32(V(5), 2)
        a.v_cndmask_b32(3, V(3), 7)
        a.v_cmp_gt_f32(V(5), 2)
        a.v_cndmask_b32(2, V(2), 5)
        a.v_cndmask_b32(3, V(3), 6)
    a.v_mov_b32(4, IMM(0))
    a.global_store_dword(4, 3, 4, glc=1)   # out_u32[0] = best_idx
    a.s_endpgm()
    return a.resolve()

def build_splitk_reduce_bias_f32():
    """Fused Split-K Reduction + Bias: out[m] = bias[m] + sum_{s=0..S-1} src[s*M + m], up to 8 loads per wait.
       USER_SGPR=8, TGID_X_EN=1: s[0:1]=src, s[2:3]=out, s[4:5]=bias, s6=S, s7=M*4, s8=wgid_x.
       VGPRS=1 (16: v0..v10), SGPRS=1 (16: s0..s9)."""
    a = Asm()
    nb = 8
    a.s_lshl_b32(9, 8, IMM(7))             # s9 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)          # v1 = tid * 4
    a.v_add_nc_u32(1, 9, 1)                # v1 = byte offset
    a.global_load_dword(2, 1, 4)           # v2 = bias[m] (in flight with first partial group)
    a.s_mov_b32(9, 6)                      # s9 = partials remaining
    a.label("grp")
    a.s_cmp_eq_u32(9, IMM(0))
    a.s_cbranch_scc1("done")
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.global_load_dword(3 + k, 1, 0)
        a.s_add_u32(0, 0, 7); a.s_addc_u32(1, 1, IMM(0))
    a.label("ld_end")
    a.s_waitcnt(0)
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("acc_end")
        a.v_add_f32(2, V(2), 3 + k)
    a.label("acc_end")
    a.s_cmp_le_u32(9, IMM(nb))
    a.s_cbranch_scc1("done")
    a.s_sub_u32(9, 9, IMM(nb))
    a.s_branch("grp")
    a.label("done")
    a.s_waitcnt(0)                         # covers bias[m] when S == 0
    a.global_store_dword(1, 2, 2, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_splitk_add_rmsnorm_f32():
    """Fused Split-K Reduce + Residual Add + dwordx4 RMSNorm (1 WG of 32 lanes):
       x[i] += sum_{s=0..S-1} partials[s*D + i];  out[i] = rmsnorm(x, w)[i].
       Eliminates separate splitk_reduce dispatch + CS_PARTIAL_FLUSH barrier after Wo & Wdown (-56 barriers/tok!).
       USER_SGPR=12, TGID_X_EN=0: s[0:1]=x, s[2:3]=partials, s[4:5]=w, s[6:7]=out,
       s8=D (mult of 128), s9=eps (f32), s10=split_k (>=1), s11=D*4 (stride bytes).
       VGPRS=1 (16: v0..v11), SGPRS=2 (24: s0..s16)."""
    a = Asm()
    a.s_mov_b32(13, LIT, lit=512)          # s13 = 512 bytes/iter (128 floats)
    a.v_mov_b32(2, IMM(0))                 # v2 = sum(x_new^2) = 0
    a.v_lshlrev_b32(1, IMM(4), 0)          # v1 = byte offset = tid * 16
    a.s_mov_b32(12, IMM(0))                # s12 = base = 0
    a.label("tile_loop")
    a.global_load_dwordx4(4, 1, 0)         # v[4:7] = x[i..i+3]
    a.s_mov_b32(14, 2); a.s_mov_b32(15, 3) # s[14:15] = partials ptr
    a.s_mov_b32(16, IMM(0))                # s16 = s = 0
    a.label("sk_loop")
    a.global_load_dwordx4(8, 1, 14)        # v[8:11] = partials[s*D + i..i+3]
    a.s_waitcnt(0)
    for k in range(4):
        a.v_add_f32(4 + k, V(4 + k), 8 + k)
    a.s_add_u32(14, 14, 11)
    a.s_addc_u32(15, 15, IMM(0))
    a.s_add_u32(16, 16, IMM(1))
    a.s_cmp_lt_u32(16, 10)
    a.s_cbranch_scc1("sk_loop")
    for k in range(4):
        a.v_fmac_f32(2, V(4 + k), 4 + k)
    a.global_store_dwordx4(1, 4, 0, glc=1) # x[i..i+3] = x_new
    a.v_add_nc_u32(1, 13, 1)
    a.s_add_u32(12, 12, LIT, lit=128)
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("tile_loop")
    a.s_waitcnt(0)
    # Wave32 butterfly sum of v2
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(0)
        a.v_add_f32(2, V(2), 3)
    # v2 = rsqrt(ss / D + eps)
    a.v_cvt_f32_u32(3, 8)
    a.v_rcp_f32(3, V(3))
    a.v_mul_f32(2, V(2), 3)
    a.v_add_f32(2, 9, 2)
    a.v_rsq_f32(2, V(2))
    # Pass 2: out = x_new * inv * w
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(12, IMM(0))
    a.label("norm_loop")
    a.global_load_dwordx4(4, 1, 0)
    a.global_load_dwordx4(8, 1, 4)
    a.s_waitcnt(0)
    for k in range(4):
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(4 + k, V(4 + k), 8 + k)
    a.global_store_dwordx4(1, 4, 6, glc=1)
    a.v_add_nc_u32(1, 13, 1)
    a.s_add_u32(12, 12, LIT, lit=128)
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("norm_loop")
    a.s_endpgm()
    return a.resolve()


def build_gdn_conv_silu_f32():
    """Depthwise causal conv1d (d_conv=4) + in-place state shift + SiLU for Qwen4-Exp GDN.
    conv_w is stored transposed [4, conv_dim] so all 4 weight loads are 128 B coalesced.
    USER_SGPR=9, TGID_X_EN=1:
      s[0:1]=conv_state[3*conv_dim], s[2:3]=conv_w[4*conv_dim], s[4:5]=qkv_in[conv_dim],
      s[6:7]=conv_out[conv_dim], s8=conv_dim*4, s9=wgid_x.
    VGPRS=1 (16: v0..v13), SGPRS=1 (16: s0..s15)."""
    a = Asm()
    a.s_lshl_b32(10, 9, IMM(7))            # s10 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)          # v1 = lane * 4
    a.v_add_nc_u32(1, 10, 1)               # v1 = off0 = c * 4
    a.v_add_nc_u32(2, 8, 1)                # v2 = off1 = off0 + stride
    a.v_add_nc_u32(3, 8, 2)                # v3 = off2 = off1 + stride
    a.v_add_nc_u32(4, 8, 3)                # v4 = off3 = off2 + stride
    a.global_load_dword(5, 1, 0)           # v5 = st0
    a.global_load_dword(6, 2, 0)           # v6 = st1
    a.global_load_dword(7, 3, 0)           # v7 = st2
    a.global_load_dword(8, 1, 4)           # v8 = cur (qkv_in)
    a.global_load_dword(9, 1, 2)           # v9 = w0
    a.global_load_dword(10, 2, 2)          # v10 = w1
    a.global_load_dword(11, 3, 2)          # v11 = w2
    a.global_load_dword(12, 4, 2)          # v12 = w3
    a.s_waitcnt(0)
    a.v_mul_f32(13, V(5), 9)               # acc = st0 * w0
    a.v_fmac_f32(13, V(6), 10)             # acc += st1 * w1
    a.v_fmac_f32(13, V(7), 11)             # acc += st2 * w2
    a.v_fmac_f32(13, V(8), 12)             # acc += cur * w3
    # Shift conv_state: st0=st1, st1=st2, st2=cur
    a.global_store_dword(1, 6, 0, glc=1)
    a.global_store_dword(2, 7, 0, glc=1)
    a.global_store_dword(3, 8, 0, glc=1)
    # SiLU(acc) = acc / (1 + 2^(-acc * log2e))
    a.v_mul_f32(9, LIT, 13, lit=0xBFB8AA3B)
    a.v_exp_f32(9, V(9))
    a.v_add_f32(9, LIT, 9, lit=0x3F800000)
    a.v_rcp_f32(9, V(9))
    a.v_mul_f32(13, V(13), 9)
    a.global_store_dword(1, 13, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_gdn_step_f32():
    """Fused L2-norm(q,k) + beta/softplus/decay + Gated DeltaNet recurrent step (S_v=128, FP16 state).
    Batches all 16 v_j via one s_load_dwordx16, computes q/k/kq norms in one interleaved butterfly,
    and processes the 16 rows in 2 groups of 8 (2 memory waits instead of 16; 25 LDS waits instead of 170).
    Uses out_j = (decay * dot(S_old, q) + dj * dot(k, q)) * q_scale so both dot products reduce together.
    Grid: grid_x = H_v * 8 (8 workgroups per V-head, 16 rows j per workgroup, 4 contiguous cols/lane).
    USER_SGPR=15, TGID_X_EN=1:
      s[0:1]=ssm_state[H_v*128*128], s[2:3]=conv_out(q|k|v), s[4:5]=ba[2*H_v],
      s[6:7]=meta(dt_bias[H_v]|ssm_a[H_v]), s[8:9]=out[H_v*128],
      s10=H_k-1, s11=H_v*4, s12=key_dim*4, s13=eps_f32, s14=q_scale_f32, s15=wgid_x.
    VGPRS=6 (56: v0..v55), SGPRS=5 (48: s0..s47)."""
    a = Asm()
    a.s_lshr_b32(16, 15, IMM(3))           # s16 = h = wgid_x >> 3
    a.s_and_b32(17, 15, IMM(7))            # s17 = blk = wgid_x & 7
    a.s_and_b32(18, 16, 10)                # s18 = kh = h & (H_k - 1)
    a.s_lshl_b32(19, 16, IMM(2))           # s19 = h * 4
    a.s_add_u32(20, 19, 11)                # s20 = (H_v + h) * 4
    a.s_load_dword(21, 4, 19)              # s21 = ba[h]
    a.s_load_dword(22, 4, 20)              # s22 = ba[H_v + h]
    a.s_load_dword(23, 6, 19)              # s23 = dt_bias[h]
    a.s_load_dword(24, 6, 20)              # s24 = ssm_a[h]
    # q_base = conv_out + kh*512, k_base = q_base + key_dim*4
    a.s_lshl_b32(25, 18, IMM(9))           # s25 = kh * 512
    a.s_add_u32(26, 2, 25); a.s_addc_u32(27, 3, IMM(0))
    a.s_add_u32(28, 26, 12); a.s_addc_u32(29, 27, IMM(0))
    a.v_lshlrev_b32(1, IMM(4), 0)          # v1 = lane * 16 (4 contiguous floats/lane)
    a.global_load_dwordx4(4, 1, 26)        # v[4..7]  = q[kh, lane*4 + 0..3]
    a.global_load_dwordx4(8, 1, 28)        # v[8..11] = k[kh, lane*4 + 0..3]
    # Compute base pointers for rows j = h*128 + blk*16 .. +15 and prefetch all 16 v_j
    a.s_lshl_b32(19, 16, IMM(7))           # s19 = h * 128
    a.s_lshl_b32(20, 17, IMM(4))           # s20 = blk * 16
    a.s_add_u32(19, 19, 20)                # s19 = row0 = h*128 + blk*16
    a.s_lshl_b32(20, 19, IMM(8))           # s20 = row0 * 256 (FP16 S byte offset)
    a.s_add_u32(0, 0, 20); a.s_addc_u32(1, 1, IMM(0))
    a.s_lshl_b32(25, 12, IMM(1))           # s25 = 2 * key_dim * 4
    a.s_lshl_b32(26, 19, IMM(2))           # s26 = row0 * 4
    a.s_add_u32(25, 25, 26)
    a.s_add_u32(2, 2, 25); a.s_addc_u32(3, 3, IMM(0))   # s[2:3] = &v[h, blk*16]
    a.s_add_u32(8, 8, 26); a.s_addc_u32(9, 9, IMM(0))   # s[8:9] = &out[h, blk*16]
    a.s_mov_b32(25, IMM(0))
    a.s_load_dwordx16(32, 2, 25)           # s[32:47] = v[h, row0 + 0..15]
    a.s_waitcnt(0)
    # Interleaved L2-norm(q), L2-norm(k), and raw dot(q, k) in one 5-step butterfly
    a.v_mul_f32(2, V(4), 4)                # v2 = sum(q^2)
    a.v_mul_f32(3, V(8), 8)                # v3 = sum(k^2)
    a.v_mul_f32(15, V(4), 8)               # v15 = dot(q, k)
    for k in (1, 2, 3):
        a.v_fmac_f32(2, V(4 + k), 4 + k)
        a.v_fmac_f32(3, V(8 + k), 8 + k)
        a.v_fmac_f32(15, V(4 + k), 8 + k)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(16, 2, xm)
        a.ds_swizzle_b32_xor(17, 3, xm)
        a.ds_swizzle_b32_xor(18, 15, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_add_f32(2, V(2), 16)
        a.v_add_f32(3, V(3), 17)
        a.v_add_f32(15, V(15), 18)
    a.v_add_f32(2, 13, 2); a.v_rsq_f32(2, V(2))         # v2 = inv_q
    a.v_add_f32(3, 13, 3); a.v_rsq_f32(3, V(3))         # v3 = inv_k
    for k in range(4):
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(8 + k, V(8 + k), 3)
    a.v_mul_f32(15, V(15), 2)
    a.v_mul_f32(15, V(15), 3)              # v15 = kq = dot(k_norm, q_norm)
    # v12 = beta = 1 / (1 + exp(-ba[h]))
    a.v_mov_b32(12, 21)
    a.v_mul_f32(12, LIT, 12, lit=0xBFB8AA3B)
    a.v_exp_f32(12, V(12))
    a.v_add_f32(12, LIT, 12, lit=0x3F800000)
    a.v_rcp_f32(12, V(12))
    # v13 = decay = exp(((ab > 20) ? ab : log(1 + exp(ab))) * ssm_a[h])
    a.v_mov_b32(13, 22)
    a.v_add_f32(13, 23, 13)
    a.v_mul_f32(2, LIT, 13, lit=0x3FB8AA3B)
    a.v_exp_f32(3, V(2))
    a.v_add_f32(3, LIT, 3, lit=0x3F800000)
    a.v_log_f32(3, V(3))
    a.v_mov_b32(16, LIT, lit=f32_bits(20.0))
    a.v_cmp_gt_f32(V(13), 16)
    a.v_cndmask_b32(3, V(3), 2)
    a.v_mul_f32(13, 24, 3)
    a.v_exp_f32(13, V(13))                 # v13 = decay
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8 (4 contiguous FP16/lane = 256 B coalesced)
    a.v_mov_b32(14, IMM(0))                # v14 = 0 (offset for scalar out store)

    # Process 16 rows in 2 groups of 8: 1 memory wait + 10 LDS waits per 8 rows
    for grp in range(2):
        for i in range(8):
            a.global_load_dwordx2(24 + 2 * i, 1, 0, off=i * 256)
        a.s_waitcnt(0)
        for i in range(8):
            r0, r1 = 24 + 2 * i, 25 + 2 * i
            a.v_cvt_f32_f16(16, V(r0))
            a.v_lshrrev_b32(20, IMM(16), r0)
            a.v_cvt_f32_f16(17, V(20))
            a.v_cvt_f32_f16(18, V(r1))
            a.v_lshrrev_b32(21, IMM(16), r1)
            a.v_cvt_f32_f16(19, V(21))
            a.v_mul_f32(40 + i, V(16), 8)  # S_old · k
            a.v_mul_f32(48 + i, V(16), 4)  # S_old · q
            for k in (1, 2, 3):
                a.v_fmac_f32(40 + i, V(16 + k), 8 + k)
                a.v_fmac_f32(48 + i, V(16 + k), 4 + k)
        for xm in (16, 8, 4, 2, 1):
            for i in range(8):
                a.ds_swizzle_b32_xor(16 + i, 40 + i, xm)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
            for i in range(8):
                a.v_add_f32(40 + i, V(40 + i), 16 + i)
            for i in range(8):
                a.ds_swizzle_b32_xor(16 + i, 48 + i, xm)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
            for i in range(8):
                a.v_add_f32(48 + i, V(48 + i), 16 + i)
        for i in range(8):
            r0, r1 = 24 + 2 * i, 25 + 2 * i
            sv = 32 + grp * 8 + i          # v_j in s[32:47]
            a.v_mul_f32(2, V(40 + i), 13)  # kv_mem = decay * dot(S_old, k)
            a.v_sub_f32(3, sv, 2)
            a.v_mul_f32(3, V(3), 12)       # v3 = dj = (v_j - kv_mem) * beta
            a.v_mul_f32(2, V(48 + i), 13)  # decay * dot(S_old, q)
            a.v_fmac_f32(2, V(3), 15)      # + dj * kq
            a.v_mul_f32(2, 14, 2)          # * q_scale
            a.global_store_dword(14, 2, 8, off=i * 4, glc=1)
            a.v_cvt_f32_f16(16, V(r0))
            a.v_lshrrev_b32(20, IMM(16), r0)
            a.v_cvt_f32_f16(17, V(20))
            a.v_cvt_f32_f16(18, V(r1))
            a.v_lshrrev_b32(21, IMM(16), r1)
            a.v_cvt_f32_f16(19, V(21))
            for k in range(4):
                a.v_mul_f32(16 + k, V(16 + k), 13)
                a.v_fmac_f32(16 + k, V(3), 8 + k)
            a.v_cvt_f16_f32(20, V(16))
            a.v_and_b32(20, LIT, 20, lit=0xFFFF)
            a.v_cvt_f16_f32(22, V(17))
            a.v_lshlrev_b32(22, IMM(16), 22)
            a.v_or_b32(20, V(20), 22)
            a.v_cvt_f16_f32(21, V(18))
            a.v_and_b32(21, LIT, 21, lit=0xFFFF)
            a.v_cvt_f16_f32(22, V(19))
            a.v_lshlrev_b32(22, IMM(16), 22)
            a.v_or_b32(21, V(21), 22)
            a.global_store_dwordx2(1, 20, 0, off=i * 256, glc=1)
        if grp == 0:
            a.s_add_u32(0, 0, LIT, lit=2048); a.s_addc_u32(1, 1, IMM(0))
            a.s_add_u32(8, 8, IMM(32));       a.s_addc_u32(9, 9, IMM(0))
    a.s_endpgm()
    return a.resolve()


def build_gdn_norm_gate_f32():
    """Per-head RMSNorm (S_v=128) * ssm_norm * sigmoid(z) for Qwen4-Exp GDN (dwordx4).
    Grid: grid_x = H_v (1 wave32 per head, 4 contiguous cols/lane, zero LDS).
    USER_SGPR=7, TGID_X_EN=1:
      s[0:1]=gdn_out[H_v*128], s[2:3]=ssm_norm[128], s[4:5]=z_cur[H_v*128], s6=eps_f32, s7=h.
    VGPRS=1 (16: v0..v15), SGPRS=1 (16: s0..s15)."""
    a = Asm()
    a.s_lshl_b32(8, 7, IMM(9))             # s8 = h * 512 B
    a.s_add_u32(0, 0, 8); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(4, 4, 8); a.s_addc_u32(5, 5, IMM(0))
    a.v_lshlrev_b32(1, IMM(4), 0)          # v1 = lane * 16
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


def build_hc_silu_scale_f32():
    """In-place scale lo_inj[i] *= inv_hc, and apply SiLU to indices i < lr.
    USER_SGPR=4, TGID_X_EN=1: s[0:1]=lo_inj, s2=lr, s3=inv_hc_f32, s4=wgid_x.
    VGPRS=0 (8: v0..v5), SGPRS=0 (8: s0..s7)."""
    a = Asm()
    a.s_lshl_b32(5, 4, IMM(5))             # s5 = wgid_x * 32
    a.v_add_nc_u32(1, 5, 0)                # v1 = i = wgid_x*32 + lane
    a.v_lshlrev_b32(2, IMM(2), 1)          # v2 = i * 4
    a.global_load_dword(3, 2, 0)
    a.s_waitcnt(0)
    a.v_mul_f32(3, 3, 3)                   # v3 = lo[i] * inv_hc (src0=s3, vsrc1=v3)
    a.v_mul_f32(4, LIT, 3, lit=0xBFB8AA3B)
    a.v_exp_f32(4, V(4))
    a.v_add_f32(4, LIT, 4, lit=0x3F800000)
    a.v_rcp_f32(4, V(4))
    a.v_mul_f32(4, V(3), 4)                # v4 = silu(v3)
    a.v_mov_b32(5, 2)                      # v5 = lr
    a.v_cmp_lt_u32(V(1), 5)                # vcc = (i < lr)
    a.v_cndmask_b32(3, V(3), 4)            # v3 = (i < lr) ? silu(v3) : v3
    a.global_store_dword(2, 3, 0, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_hc_collapse_f32():
    """Hyper-Connection gated mean collapse: out[i] = inv_hc * sum_{s=0..hc-1} xn[s,i] * sigmoid(gate[s,i]).
    Batches up to 4 streams (8 loads) per wait.
    USER_SGPR=9, TGID_X_EN=1:
      s[0:1]=xn, s[2:3]=gate, s[4:5]=out_cur, s6=hc, s7=D*4, s8=inv_hc_f32, s9=wgid_x.
    VGPRS=1 (16: v0..v10), SGPRS=1 (16: s0..s10)."""
    a = Asm()
    nb = 4
    a.s_lshl_b32(10, 9, IMM(7))            # s10 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)          # v1 = lane * 4
    a.v_add_nc_u32(1, 10, 1)               # v1 = i * 4
    a.v_mov_b32(2, IMM(0))                 # v2 = acc = 0.0
    a.s_mov_b32(10, 6)                     # s10 = streams remaining
    a.label("grp")
    a.s_cmp_eq_u32(10, IMM(0))
    a.s_cbranch_scc1("done")
    for k in range(nb):
        a.s_cmp_le_u32(10, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.global_load_dword(3 + k, 1, 0)       # v[3+k] = xn[s, i]
        a.global_load_dword(7 + k, 1, 2)       # v[7+k] = gate[s, i]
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
    a.v_mul_f32(2, 8, 2)                   # acc *= inv_hc
    a.global_store_dword(1, 2, 4, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_hc_combine_f32():
    """Hyper-Connection scatter combine: res_hc[s,i] += (2 / (1 + exp(-inject[s]))) * block_out[i].
    Batches up to 4 streams per wait.
    USER_SGPR=8, TGID_X_EN=1:
      s[0:1]=res_hc, s[2:3]=block_out, s[4:5]=inject, s6=hc, s7=D*4, s8=wgid_x.
    VGPRS=0 (8: v0..v7), SGPRS=2 (24: s0..s17)."""
    a = Asm()
    nb = 4
    a.s_lshl_b32(9, 8, IMM(7))             # s9 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 9, 1)                # v1 = i * 4
    a.global_load_dword(2, 1, 2)           # v2 = block_out[i]
    a.s_mov_b32(9, 6)                      # s9 = streams remaining
    a.s_mov_b32(10, IMM(0))                # s10 = inject byte offset
    a.label("grp")
    a.s_cmp_eq_u32(9, IMM(0))
    a.s_cbranch_scc1("done")
    a.s_mov_b32(16, 0); a.s_mov_b32(17, 1) # s[16:17] = store ptr for this group
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.s_load_dword(11 + k, 4, 10)          # s[11+k] = inject[s]
        a.global_load_dword(3 + k, 1, 0)       # v[3+k] = res_hc[s, i]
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
        a.v_mul_f32(7, LIT, 7, lit=0x40000000) # * 2.0
        a.v_fmac_f32(3 + k, V(7), 2)           # res_hc[s, i] += w * block_out[i]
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


def _emit_pair_update(a, v_val, v_idx, v_tmp):
    """Argmax update of the running pair (v2 = value, v3 = index) with the candidate (v_val, v_idx):
    a greater value wins; a value with the same bits keeps the lower index. Same instructions as the
    lane reduction of argmax_p1_f32 / argmax_p2_f32."""
    a.v_cmp_lt_u32(V(v_idx), 3)
    a.v_cndmask_b32(v_tmp, V(3), v_idx)
    a.v_cmp_eq_u32(V(v_val), 2)
    a.v_cndmask_b32(3, V(3), v_tmp)
    a.v_cmp_gt_f32(V(v_val), 2)
    a.v_cndmask_b32(2, V(2), v_val)
    a.v_cndmask_b32(3, V(3), v_idx)

def _emit_wave_pair_reduce(a):
    """Butterfly over the 32 lanes of the pair (v2, v3); every lane ends with the wave result."""
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(5, 2, xm)
        a.ds_swizzle_b32_xor(6, 3, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        _emit_pair_update(a, 5, 6, 7)

def _emit_gemv_argmax_epilogue(a, s_m, v_wg4, s_tmp):
    """GEMV epilogue for greedy decoding: instead of y[row] = v2, write the wave's argmax pair.
    v1 = row * 4, v2 = row value, s_m = number of valid rows M, v_wg4 = wgid * 4 (all lanes),
    s[6:7] = pair base: vals[wgid] at +0, idx[wgid] at +(s9 >> 5) (= Mp / 32 * 4).
    A lane starts like an argmax_p1_f32 lane, (-1e30, 0), and takes its row if row < M and the value
    is greater than -1e30."""
    a.v_lshrrev_b32(26, IMM(2), 1)         # v26 = row
    a.v_mov_b32(27, s_m)                   # v27 = M
    a.v_mov_b32(28, LIT, lit=f32_bits(-1e30))
    a.v_cmp_lt_u32(V(26), 27)              # vcc = row < M
    a.v_cndmask_b32(2, V(28), 2)
    a.v_cmp_gt_f32(V(2), 28)               # vcc = value > -1e30
    a.v_cndmask_b32(2, V(28), 2)
    a.v_cndmask_b32(3, IMM(0), 26)
    _emit_wave_pair_reduce(a)
    a.global_store_dword(v_wg4, 2, 6, glc=1)
    a.s_lshr_b32(s_tmp, 9, IMM(5))
    a.s_add_u32(6, 6, s_tmp); a.s_addc_u32(7, 7, IMM(0))
    a.global_store_dword(v_wg4, 3, 6, glc=1)


def build_hc_combine_rmsnorm_f32():
    """Fused Split-K Reduce + Hyper-Connection combine + per-stream dwordx4 RMSNorm (grid_x = hc streams).
    For stream s = wgid_x:
      b[i]          = sum_{k=0..split_k-1} partials[k * stride_floats + i]
      w             = 2.0f / (1.0f + expf(-inject[s]))
      res_hc[s, i] += w * b[i]
      hc_xn[s, i]   = rmsnorm(res_hc[s], norm_w[s], D, eps)[i]
    Handles both split_k == 1 (direct block_out) and split_k > 1 (GEMV partials after ssm_out/wo).
    Eliminates splitk_reduce + hc_combine + 4x rmsnorm (6 dispatches -> 1) and up to 2 barriers/half-layer.
    USER_SGPR=14, TGID_X_EN=1:
      s[0:1]=res_hc, s[2:3]=partials, s[4:5]=inject, s[6:7]=norm_w, s[8:9]=hc_xn_out,
      s10=D (mult of 128), s11=eps_f32, s12=split_k, s13=stride_bytes, s14=wgid_x (stream s).
    VGPRS=2 (24: v0..v19), SGPRS=2 (24: s0..s21)."""
    a = Asm()
    a.s_lshl_b32(15, 14, IMM(2))           # s15 = s * 4
    a.s_load_dword(16, 4, 15)              # s16 = inject[s]
    a.s_lshl_b32(15, 10, IMM(2))           # s15 = D * 4
    a.s_mul_i32(15, 14, 15)                # s15 = s * D * 4
    a.s_add_u32(0, 0, 15); a.s_addc_u32(1, 1, IMM(0))  # res_hc += s * D * 4
    a.s_add_u32(6, 6, 15); a.s_addc_u32(7, 7, IMM(0))  # norm_w += s * D * 4
    a.s_add_u32(8, 8, 15); a.s_addc_u32(9, 9, IMM(0))  # hc_xn  += s * D * 4
    a.s_mov_b32(15, LIT, lit=512)          # s15 = 512 B/iter (128 floats)
    a.v_mov_b32(2, IMM(0))                 # v2 = sum(r^2)
    a.v_lshlrev_b32(1, IMM(4), 0)          # v1 = tid * 16
    a.s_mov_b32(17, IMM(0))                # s17 = base = 0
    a.s_waitcnt(0)                         # ensure s16 = inject[s] ready
    a.v_mov_b32(12, 16)                    # v12 = inject[s]
    a.v_mul_f32(12, LIT, 12, lit=0xBFB8AA3B) # -inject[s] * log2e
    a.v_exp_f32(12, V(12))
    a.v_add_f32(12, LIT, 12, lit=0x3F800000)
    a.v_rcp_f32(12, V(12))
    a.v_add_f32(12, V(12), 12)             # v12 = 2 / (1 + exp(-inject[s]))
    a.label("comb_sum_loop")
    a.global_load_dwordx4(4, 1, 0)         # v[4:7] = res_hc[s, i..i+3]
    a.s_mov_b32(18, 2); a.s_mov_b32(19, 3) # s[18:19] = partials ptr
    a.global_load_dwordx4(8, 1, 18)        # v[8:11] = partials[0, i..i+3]
    a.s_mov_b32(20, IMM(1))                # s20 = k = 1
    a.s_cmp_lt_u32(20, 12)
    a.s_cbranch_scc0("sk_done")
    a.s_waitcnt(0)                         # ensure v[8:11] ready before accumulating k>=1
    a.label("sk_loop")
    a.s_add_u32(18, 18, 13); a.s_addc_u32(19, 19, IMM(0))
    a.global_load_dwordx4(16, 1, 18)       # v[16:19] = partials[k, i..i+3]
    a.s_waitcnt(0)
    for k in range(4):
        a.v_add_f32(8 + k, V(8 + k), 16 + k)
    a.s_add_u32(20, 20, IMM(1))
    a.s_cmp_lt_u32(20, 12)
    a.s_cbranch_scc1("sk_loop")
    a.label("sk_done")
    a.s_waitcnt(0)                         # ensure v[4:7] and v[8:11] ready for split_k == 1
    for k in range(4):
        a.v_fmac_f32(4 + k, V(12), 8 + k)  # r = res_hc + w * b
        a.v_fmac_f32(2, V(4 + k), 4 + k)   # ss += r^2
    a.global_store_dwordx4(1, 4, 0, glc=1) # res_hc[s, i..i+3] = r
    a.v_add_nc_u32(1, 15, 1)
    a.s_add_u32(17, 17, LIT, lit=128)
    a.s_cmp_lt_u32(17, 10)
    a.s_cbranch_scc1("comb_sum_loop")
    a.s_waitcnt(0)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(0)
        a.v_add_f32(2, V(2), 3)
    a.v_cvt_f32_u32(3, 10)                 # float(D)
    a.v_rcp_f32(3, V(3))                   # 1 / D
    a.v_mul_f32(2, V(2), 3)                # ss / D
    a.v_add_f32(2, 11, 2)                  # ss / D + eps
    a.v_rsq_f32(2, V(2))                   # inv_rms
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(17, IMM(0))
    a.label("norm_loop")
    a.global_load_dwordx4(4, 1, 0)         # r (hot in L0/L1)
    a.global_load_dwordx4(8, 1, 6)         # norm_w[s]
    a.s_waitcnt(0)
    for k in range(4):
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(4 + k, V(4 + k), 8 + k)
    a.global_store_dwordx4(1, 4, 8, glc=1) # hc_xn[s, i..i+3]
    a.v_add_nc_u32(1, 15, 1)
    a.s_add_u32(17, 17, LIT, lit=128)
    a.s_cmp_lt_u32(17, 10)
    a.s_cbranch_scc1("norm_loop")
    a.s_endpgm()
    return a.resolve()


def build_splitk_hc_silu_scale_f32():
    """Fused Split-K Reduce + HC scale (* inv_hc) + SiLU on [0..lr-1], issuing up to 8 loads per wait.
    USER_SGPR=8, TGID_X_EN=1:
      s[0:1]=src_partials, s[2:3]=dst_lo_inj, s4=split_k, s5=stride_bytes, s6=lr, s7=inv_hc_f32, s8=wgid_x.
    VGPRS=1 (16: v0..v11), SGPRS=1 (16: s0..s9)."""
    a = Asm()
    nb = 8
    a.s_lshl_b32(9, 8, IMM(5))             # s9 = wgid_x * 32
    a.v_add_nc_u32(1, 9, 0)                # v1 = i = wgid_x*32 + lane
    a.v_lshlrev_b32(2, IMM(2), 1)          # v2 = i * 4
    a.v_mov_b32(3, IMM(0))                 # v3 = acc = 0.0
    a.s_mov_b32(9, 4)                      # s9 = partials remaining
    a.label("grp")
    a.s_cmp_eq_u32(9, IMM(0))
    a.s_cbranch_scc1("done")
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.global_load_dword(4 + k, 2, 0)
        a.s_add_u32(0, 0, 5); a.s_addc_u32(1, 1, IMM(0))
    a.label("ld_end")
    a.s_waitcnt(0)
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("acc_end")
        a.v_add_f32(3, V(3), 4 + k)
    a.label("acc_end")
    a.s_cmp_le_u32(9, IMM(nb))
    a.s_cbranch_scc1("done")
    a.s_sub_u32(9, 9, IMM(nb))
    a.s_branch("grp")
    a.label("done")
    a.v_mul_f32(3, 7, 3)                   # v3 = acc * inv_hc
    a.v_mul_f32(4, LIT, 3, lit=0xBFB8AA3B)
    a.v_exp_f32(4, V(4))
    a.v_add_f32(4, LIT, 4, lit=0x3F800000)
    a.v_rcp_f32(4, V(4))
    a.v_mul_f32(4, V(3), 4)                # v4 = silu(v3)
    a.v_mov_b32(5, 6)                      # v5 = lr
    a.v_cmp_lt_u32(V(1), 5)                # vcc = (i < lr)
    a.v_cndmask_b32(3, V(3), 4)            # v3 = (i < lr) ? silu(v3) : v3
    a.global_store_dword(2, 3, 2, glc=1)
    a.s_endpgm()
    return a.resolve()


RMSNORM_WG_MAX_D = 4096                    # 32 waves x 128 floats: largest workgroup (1024 threads)
RMSNORM_WG_BANKS = 8                       # partial vectors loaded per round trip
RMSNORM_WG_REL_TOL = 1e-6                  # max |out - out_1wave| / |out_1wave| (sum-of-squares order)

def build_rmsnorm_wg_f32():
    """Workgroup RMSNorm with optional residual / split-K / Hyper-Connection add (one wave per 128 floats).
    Workgroup g (grid_x = streams, local_x = D/4, D a multiple of 128 and <= 4096, nw = D/128 waves):
      x_g = x + g*D, w_g = w + g*D, out_g = out + g*D  (partials are shared by all workgroups)
      plain (flags bit1 = 0):  xn[i] = ((x_g[i] + p_0[i]) + p_1[i]) + ... + p_{S-1}[i]
      HC    (flags bit1 = 1):  b[i] = p_0[i] + ... + p_{S-1}[i];  xn[i] = x_g[i] + (2 / (1 + exp(-inject[g]))) * b[i]
      out_g[i] = (xn[i] * rsqrt(sum(xn^2) / D + eps)) * w_g[i];  x_g[i] = xn[i] if flags bit0.
    xn is bit-identical to rmsnorm/add_rmsnorm/splitk_add_rmsnorm/hc_combine_rmsnorm; only the order of
    the sum of squares differs (per-wave butterfly, then a sum of the nw wave totals read from LDS).
    Each lane keeps its 4 values of xn in VGPRs, so x is never read back after it is written.
    USER_SGPR=15, TGID_X_EN=1, LDS 128 B (COMPUTE_PGM_RSRC2.LDS_SIZE = 1 -> 512 B on GFX10):
      s[0:1]=x, s[2:3]=partials, s[4:5]=w, s[6:7]=out, s[8:9]=inject (HC only), s10=D, s11=eps_f32,
      s12=S (number of partial vectors, >= 0), s13=partial stride bytes, s14=flags, s15=wgid_x.
    VGPRS=6 (56: v0..v48), SGPRS=2 (24: s0..s21)."""
    a = Asm()
    nb = RMSNORM_WG_BANKS
    a.s_and_b32(20, 14, IMM(2))            # HC flag: start the inject[g] load early
    a.s_cbranch_scc0("no_inj")
    a.s_lshl_b32(20, 15, IMM(2))
    a.s_load_dword(20, 8, 20)              # s20 = inject[g]
    a.label("no_inj")
    a.s_lshl_b32(16, 10, IMM(2))           # s16 = D * 4
    a.s_mul_i32(16, 15, 16)                # s16 = g * D * 4
    a.s_add_u32(0, 0, 16); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(4, 4, 16); a.s_addc_u32(5, 5, IMM(0))
    a.s_add_u32(6, 6, 16); a.s_addc_u32(7, 7, IMM(0))
    a.v_lshlrev_b32(1, IMM(4), 0)          # v1 = local_id * 16 (wave w, lane l: floats w*128 + 4l .. +3)
    a.global_load_dwordx4(4, 1, 0)         # v[4:7]  = x_g
    a.global_load_dwordx4(8, 1, 4)         # v[8:11] = w_g
    for k in range(4):
        a.v_mov_b32(12 + k, IMM(0))        # v[12:15] = b = 0 (HC sum)
    a.s_mov_b32(18, 2); a.s_mov_b32(19, 3) # s[18:19] = partial pointer
    a.s_mov_b32(17, 12)                    # s17 = partial vectors left
    a.label("grp")
    a.s_cmp_eq_u32(17, IMM(0))
    a.s_cbranch_scc1("grp_done")
    for k in range(nb):                    # issue up to 8 partial loads, then one wait
        a.s_cmp_le_u32(17, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.global_load_dwordx4(16 + 4 * k, 1, 18)
        a.s_add_u32(18, 18, 13); a.s_addc_u32(19, 19, IMM(0))
    a.label("ld_end")
    a.s_waitcnt(0)
    a.s_and_b32(21, 14, IMM(2))
    a.s_cbranch_scc1("acc_hc")
    for k in range(nb):                    # plain: xn = x + p_0 + p_1 + ...
        a.s_cmp_le_u32(17, IMM(k))
        a.s_cbranch_scc1("acc_end")
        for j in range(4):
            a.v_add_f32(4 + j, V(4 + j), 16 + 4 * k + j)
    a.s_branch("acc_end")
    a.label("acc_hc")
    for k in range(nb):                    # HC: b = p_0 + p_1 + ...
        a.s_cmp_le_u32(17, IMM(k))
        a.s_cbranch_scc1("acc_end")
        for j in range(4):
            a.v_add_f32(12 + j, V(12 + j), 16 + 4 * k + j)
    a.label("acc_end")
    a.s_cmp_le_u32(17, IMM(nb))
    a.s_cbranch_scc1("grp_done")
    a.s_sub_u32(17, 17, IMM(nb))
    a.s_branch("grp")
    a.label("grp_done")
    a.s_waitcnt(0)                         # x, w (S == 0) and inject[g]
    a.s_and_b32(21, 14, IMM(2))
    a.s_cbranch_scc0("no_hc")
    a.v_mov_b32(48, 20)                    # v48 = inject[g]
    a.v_mul_f32(48, LIT, 48, lit=0xBFB8AA3B)
    a.v_exp_f32(48, V(48))
    a.v_add_f32(48, LIT, 48, lit=0x3F800000)
    a.v_rcp_f32(48, V(48))
    a.v_add_f32(48, V(48), 48)             # v48 = 2 / (1 + exp(-inject[g]))
    for j in range(4):
        a.v_fmac_f32(4 + j, V(48), 12 + j) # xn = x + w_inj * b
    a.label("no_hc")
    # Sum of squares: lane, wave butterfly, then the nw wave totals through LDS
    a.v_mul_f32(2, V(4), 4)
    for k in (5, 6, 7):
        a.v_fmac_f32(2, V(k), k)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_add_f32(2, V(2), 3)
    a.v_lshrrev_b32(3, IMM(5), 0)          # wave index
    a.v_lshlrev_b32(3, IMM(2), 3)
    a.ds_write_b32(3, 2)                   # LDS[wave * 4] = wave total
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    a.s_barrier()
    a.s_lshr_b32(21, 10, IMM(7))           # s21 = nw = D / 128
    a.v_mov_b32(16, 21)
    a.v_and_b32(3, IMM(31), 0)             # lane
    a.v_cmp_lt_u32(V(3), 16)               # vcc = lane < nw
    a.v_lshlrev_b32(3, IMM(2), 3)
    a.v_cndmask_b32(3, IMM(0), 3)          # LDS address (0 for lanes >= nw)
    a.ds_read_b32(2, 3)
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    a.v_cndmask_b32(2, IMM(0), 2)          # 0.0 for lanes >= nw
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_add_f32(2, V(2), 3)
    a.v_cvt_f32_u32(3, 10)                 # float(D)
    a.v_rcp_f32(3, V(3))
    a.v_mul_f32(2, V(2), 3)                # ss / D
    a.v_add_f32(2, 11, 2)                  # + eps
    a.v_rsq_f32(2, V(2))                   # inv_rms
    a.s_and_b32(21, 14, IMM(1))
    a.s_cbranch_scc0("no_wb")
    a.global_store_dwordx4(1, 4, 0, glc=1) # x_g = xn
    a.label("no_wb")
    for j in range(4):
        a.v_mul_f32(16 + j, V(4 + j), 2)
        a.v_mul_f32(16 + j, V(16 + j), 8 + j)
    a.global_store_dwordx4(1, 16, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_qsa_qk_norm_rope_kv_bf16():
    """Fused Qwen4-Exp QSA QK-RMSNorm + partial NeoX RoPE (head_dim=256, rdim=64) + BF16 K/V cache store.
    Grid: grid_x = n_heads + n_kv_heads (1 wave32/head, 4x dwordx2 = 8 floats/lane, 0 LDS).
      - wgid_x < n_heads: RMSNorm(q_full[2*h]) with qk_norm[0..255] + partial RoPE[0..63] -> store in-place.
      - wgid_x >= n_heads (kvh = wgid_x - n_heads): RMSNorm(k_in[kvh]) with qk_norm[256..511] + partial RoPE[0..63]
        -> pack BF16 to k_cache_pos[kvh]; also pack v_in[kvh] (at k_in + kv_bytes) to v_cache_pos[kvh].
    USER_SGPR=15, TGID_X_EN=1:
      s[0:1]=q_full, s[2:3]=k_in (v_in at +kv_bytes), s[4:5]=qk_norm([q_norm(256)|k_norm(256)]),
      s[6:7]=rope_cs_pos([cos(32)|sin(32)]), s[8:9]=k_cache_pos_bf16, s[10:11]=v_cache_pos_bf16,
      s12=n_heads, s13=eps_f32, s14=kv_bytes (n_kv_heads*1024), s15=wgid_x.
    VGPRS=2 (24: v0..v22), SGPRS=2 (24: s0..s21)."""
    a = Asm()
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8 (FP32 dwordx2 offset)
    a.v_lshlrev_b32(2, IMM(2), 0)          # v2 = lane * 4 (BF16 dword offset)
    a.s_cmp_lt_u32(15, 12)                 # scc = (wgid_x < n_heads)
    a.s_cbranch_scc0("is_kv")
    # Q head: s[16:17] = q_full + (2*h)*1024 = q_full + (h << 11), s[18:19] = qk_norm + 0
    a.s_lshl_b32(20, 15, IMM(11))
    a.s_add_u32(16, 0, 20); a.s_addc_u32(17, 1, IMM(0))
    a.s_mov_b32(18, 4);     a.s_mov_b32(19, 5)
    a.s_branch("do_norm")
    a.label("is_kv")
    # K head: kvh = wgid_x - n_heads; s[16:17] = k_in + kvh*1024, s[18:19] = qk_norm + 1024
    a.s_sub_u32(21, 15, 12)                # s21 = kvh
    a.s_lshl_b32(20, 21, IMM(10))          # s20 = kvh * 1024
    a.s_add_u32(16, 2, 20); a.s_addc_u32(17, 3, IMM(0))
    a.s_add_u32(18, 4, LIT, lit=1024); a.s_addc_u32(19, 5, IMM(0))
    a.label("do_norm")
    for c in range(4):
        a.global_load_dwordx2(4 + c * 2, 1, 16, off=c * 256)
        a.global_load_dwordx2(12 + c * 2, 1, 18, off=c * 256)
    a.s_waitcnt(0)
    # RMSNorm across 256 elements (8 per lane)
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
    # Partial NeoX RoPE on first 64 elements (v4=x[2*lane], v5=x[2*lane+1]; pair across lane^16)
    a.v_and_b32(12, IMM(15), 0)
    a.v_lshlrev_b32(12, IMM(3), 12)        # v12 = (lane & 15) * 8
    a.global_load_dwordx2(14, 12, 6, off=0)   # v14=cos[2*i], v15=cos[2*i+1]
    a.global_load_dwordx2(16, 12, 6, off=128) # v16=sin[2*i], v17=sin[2*i+1]
    a.ds_swizzle_b32_xor(18, 4, 16)        # v18 = partner(v4)
    a.ds_swizzle_b32_xor(19, 5, 16)        # v19 = partner(v5)
    a.s_waitcnt(0)
    a.v_mov_b32(3, IMM(16))
    a.v_cmp_lt_u32(V(0), 3)                # vcc = (lane < 16)
    # Even element (v4): lane<16 -> v4*c - v18*s; lane>=16 -> v4*c + v18*s
    a.v_mul_f32(20, V(4), 14)
    a.v_mul_f32(21, V(18), 16)
    a.v_sub_f32(22, V(20), 21)
    a.v_add_f32(20, V(20), 21)
    a.v_cndmask_b32(4, V(20), 22)
    # Odd element (v5): lane<16 -> v5*c - v19*s; lane>=16 -> v5*c + v19*s
    a.v_mul_f32(20, V(5), 15)
    a.v_mul_f32(21, V(19), 17)
    a.v_sub_f32(22, V(20), 21)
    a.v_add_f32(20, V(20), 21)
    a.v_cndmask_b32(5, V(20), 22)
    # Store Q in-place OR pack K+V to BF16 caches
    a.s_cmp_lt_u32(15, 12)
    a.s_cbranch_scc0("store_kv")
    for c in range(4):
        a.global_store_dwordx2(1, 4 + c * 2, 16, off=c * 256, glc=1)
    a.s_endpgm()
    a.label("store_kv")
    # k_cache_pos += kvh * 512; v_cache_pos += kvh * 512; v_in = k_in_head + kv_bytes
    a.s_lshl_b32(20, 21, IMM(9))           # s20 = kvh * 512 (BF16 head size)
    a.s_add_u32(8, 8, 20);   a.s_addc_u32(9, 9, IMM(0))
    a.s_add_u32(10, 10, 20); a.s_addc_u32(11, 11, IMM(0))
    a.s_add_u32(16, 16, 14); a.s_addc_u32(17, 17, IMM(0))  # s[16:17] = &v_in[kvh]
    # Start loading V[kvh] while packing K[kvh] to BF16 (round-to-nearest-even: +0x7FFF + ((u>>16)&1))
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


def build_qsa_flash_gqa_bf16_gate():
    """4-Token-Unrolled Online-Softmax BF16 FlashGQA + Sigmoid Gate for Qwen4-Exp QSA (head_dim=256).
    Grid: grid_x = n_heads (1 wave32/head, 8 floats/lane). Used for short sequences (seq_len <= 32).
    USER_SGPR=12, TGID_X_EN=1:
      s[0:1]=q_full, s[2:3]=k_cache_bf16, s[4:5]=v_cache_bf16, s[6:7]=xb_out,
      s8=seq_len, s9=kv_stride_bytes (kv_dim*2), s10=kv_mul_shift, s11=inv_sqrt_hd_f32, s12=wgid_x (h).
    VGPRS=5 (48: v0..v47), SGPRS=1 (16: s0..s15)."""
    a = Asm()
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8 (FP32 dwordx2 offset)
    a.v_lshlrev_b32(2, IMM(2), 0)          # v2 = lane * 4 (BF16 dword offset)
    a.s_lshl_b32(13, 12, IMM(11))          # s13 = h * 2048
    a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
    a.s_lshl_b32(13, 12, IMM(10))          # s13 = h * 1024
    a.s_add_u32(6, 6, 13); a.s_addc_u32(7, 7, IMM(0))
    a.s_lshr_b32(14, 12, 10)               # s14 = kvh
    a.s_lshl_b32(14, 14, IMM(9))           # s14 = kvh * 512
    a.s_add_u32(2, 2, 14); a.s_addc_u32(3, 3, IMM(0))
    a.s_add_u32(4, 4, 14); a.s_addc_u32(5, 5, IMM(0))
    for c in range(4):
        a.global_load_dwordx2(4 + c * 2, 1, 0, off=c * 256)
    for k in range(8):
        a.v_mov_b32(12 + k, IMM(0))
    a.v_mov_b32(20, LIT, lit=f32_bits(-1e30))
    a.v_mov_b32(21, IMM(0))
    a.s_mov_b32(13, IMM(0))                # s13 = t = 0
    a.s_waitcnt(0)

    # 4-token unrolled main loop: v[24..39] = 4x4 BF16 K/V, v[40..43] = s0..s3, v[44..47] = scratch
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
        a.v_max_f32(44, V(44), 40 + u)     # v44 = m_new
    a.v_sub_f32(45, V(20), 44)
    a.v_mul_f32(45, LIT, 45, lit=0x3FB8AA3B)
    a.v_exp_f32(45, V(45))                 # v45 = alpha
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


def build_qsa_flash_gqa_split_bf16():
    """Stage-1 Flash-Decoding Split-Sequence BF16 Attention for Qwen4-Exp QSA (head_dim=256).
    Grid: (n_heads, n_splits, 1), Local: (32, 1, 1). Each workgroup (h, sp) processes tokens
    t in [sp*chunk, min((sp+1)*chunk, seq_len)) with 4-token unrolling and writes unnormalized
    O_part[h, sp, 0..255] and {m, l} to ml_va[h, sp].
    USER_SGPR=16, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=q_full, s[2:3]=k_cache_bf16, s[4:5]=v_cache_bf16, s[6:7]=o_part_va, s[8:9]=ml_va,
      s10=seq_len, s11=kv_stride_bytes, s12=kv_mul_shift, s13=inv_sqrt_hd_f32,
      s14=chunk, s15=n_splits, s16=wgid_x (h), s17=wgid_y (sp).
    VGPRS=5 (48: v0..v47), SGPRS=2 (24: s0..s23)."""
    a = Asm()
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8
    a.v_lshlrev_b32(2, IMM(2), 0)          # v2 = lane * 4
    # q_ptr = q_full + h * 2048
    a.s_lshl_b32(18, 16, IMM(11))
    a.s_add_u32(0, 0, 18); a.s_addc_u32(1, 1, IMM(0))
    # slot = h * n_splits + sp; o_part += slot * 1024; ml += slot * 8
    a.s_mul_i32(18, 16, 15)
    a.s_add_u32(18, 18, 17)                # s18 = slot
    a.s_lshl_b32(19, 18, IMM(10))          # slot * 1024
    a.s_add_u32(6, 6, 19); a.s_addc_u32(7, 7, IMM(0))
    a.s_lshl_b32(19, 18, IMM(3))           # slot * 8
    a.s_add_u32(8, 8, 19); a.s_addc_u32(9, 9, IMM(0))
    # t_start = sp * chunk; t_end = min(t_start + chunk, seq_len)
    a.s_mul_i32(19, 17, 14)                # s19 = t_start
    a.s_add_u32(20, 19, 14)                # s20 = t_start + chunk
    a.s_cmp_lt_u32(10, 20)                 # seq_len < t_end ?
    a.s_cbranch_scc0("tend_ok")
    a.s_mov_b32(20, 10)
    a.label("tend_ok")
    for k in range(8):
        a.v_mov_b32(12 + k, IMM(0))
    a.v_mov_b32(20, LIT, lit=f32_bits(-1e30))
    a.v_mov_b32(21, IMM(0))
    a.s_cmp_lt_u32(19, 20)                 # empty split?
    a.s_cbranch_scc0("store_part")
    # kvh = h >> kv_mul_shift; advance k/v ptrs by kvh*512 + t_start*kv_stride_bytes
    a.s_lshr_b32(21, 16, 12)
    a.s_lshl_b32(21, 21, IMM(9))           # kvh * 512
    a.s_mul_i32(22, 19, 11)                # t_start * kv_stride_bytes (fits in 32-bit for <=4 GB KV)
    a.s_add_u32(21, 21, 22)
    a.s_add_u32(2, 2, 21); a.s_addc_u32(3, 3, IMM(0))
    a.s_add_u32(4, 4, 21); a.s_addc_u32(5, 5, IMM(0))
    for c in range(4):
        a.global_load_dwordx2(4 + c * 2, 1, 0, off=c * 256)
    a.s_waitcnt(0)

    a.label("t4_check")
    a.s_add_u32(21, 19, IMM(4))
    a.s_cmp_le_u32(21, 20)
    a.s_cbranch_scc0("t1_check")
    for u in range(4):
        for c in range(4):
            a.global_load_dword(24 + u * 4 + c, 2, 2, off=c * 128)
        a.s_add_u32(2, 2, 11); a.s_addc_u32(3, 3, IMM(0))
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
        a.v_mul_f32(40 + u, 13, 40 + u)
    for u in range(4):
        for c in range(4):
            a.global_load_dword(24 + u * 4 + c, 2, 4, off=c * 128)
        a.s_add_u32(4, 4, 11); a.s_addc_u32(5, 5, IMM(0))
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
    a.s_add_u32(19, 19, IMM(4))
    a.s_branch("t4_check")

    a.label("t1_check")
    a.s_cmp_lt_u32(19, 20)
    a.s_cbranch_scc0("store_part")
    a.label("t_loop")
    for c in range(4):
        a.global_load_dword(22 + c, 2, 2, off=c * 128)
    a.s_add_u32(2, 2, 11); a.s_addc_u32(3, 3, IMM(0))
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
    a.v_mul_f32(26, 13, 26)
    for c in range(4):
        a.global_load_dword(22 + c, 2, 4, off=c * 128)
    a.s_add_u32(4, 4, 11); a.s_addc_u32(5, 5, IMM(0))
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
    a.s_add_u32(19, 19, IMM(1))
    a.s_cmp_lt_u32(19, 20)
    a.s_cbranch_scc1("t_loop")

    a.label("store_part")
    for c in range(4):
        a.global_store_dwordx2(1, 12 + c * 2, 6, off=c * 256, glc=1)
    a.v_mov_b32(3, IMM(0))
    a.global_store_dwordx2(3, 20, 8, off=0, glc=1) # ml_va[slot] = {m, l}
    a.s_endpgm()
    return a.resolve()


def build_qsa_flash_gqa_combine_gate():
    """Stage-2 Flash-Decoding Combine + Sigmoid Gate for Qwen4-Exp QSA (head_dim=256, 1 <= n_splits <= 32).
    Grid: (n_heads, 1, 1), Local: (32, 1, 1). Combines n_splits partial (O_part, m, l) via log-sum-exp,
    multiplies by sigmoid(gate_h), and writes xb_out[h]. Zero LDS (uses ds_bpermute_b32 for split scale broadcast).
    USER_SGPR=10, TGID_X_EN=1:
      s[0:1]=q_full, s[2:3]=o_part_va, s[4:5]=ml_va, s[6:7]=xb_out, s8=n_splits, s9=0, s10=wgid_x (h).
    VGPRS=5 (48: v0..v43), SGPRS=2 (24: s0..s17)."""
    a = Asm()
    a.v_lshlrev_b32(1, IMM(3), 0)          # v1 = lane * 8
    # gate_ptr = q_full + (2*h + 1) * 1024; xb_ptr = xb_out + h * 1024
    a.s_lshl_b32(11, 10, IMM(11))
    a.s_add_u32(11, 11, LIT, lit=1024)
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_lshl_b32(11, 10, IMM(10))
    a.s_add_u32(6, 6, 11); a.s_addc_u32(7, 7, IMM(0))
    # o_part += h * n_splits * 1024; ml += h * n_splits * 8
    a.s_mul_i32(11, 10, 8)
    a.s_lshl_b32(12, 11, IMM(10))
    a.s_add_u32(2, 2, 12); a.s_addc_u32(3, 3, IMM(0))
    a.s_lshl_b32(12, 11, IMM(3))
    a.s_add_u32(4, 4, 12); a.s_addc_u32(5, 5, IMM(0))
    # Load {m_l, l_l} for lane < n_splits; prefetch gate[h] into v[4..11]
    for c in range(4):
        a.global_load_dwordx2(4 + c * 2, 1, 0, off=c * 256)
    a.v_mov_b32(14, 8)                     # v14 = n_splits
    a.v_cmp_lt_u32(V(0), 14)               # vcc = (lane < n_splits)
    a.v_cndmask_b32(2, IMM(0), 1)          # v2 = (lane < n_splits) ? lane*8 : 0
    a.global_load_dwordx2(20, 2, 4, off=0) # v20 = m_l, v21 = l_l
    for k in range(8):
        a.v_mov_b32(12 + k, IMM(0))        # O_final[0..7] = 0
    a.s_waitcnt(0)
    # Mask lanes >= n_splits: m = -1e30, l = 0.0
    a.v_mov_b32(22, LIT, lit=f32_bits(-1e30))
    a.v_cndmask_b32(20, V(22), 20)
    a.v_cndmask_b32(21, IMM(0), 21)
    # Global max m_global across lanes -> v22
    a.v_mov_b32(22, V(20))
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(23, 22, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_max_f32(22, V(22), 23)
    # e_l = (lane < n_splits) ? exp((m_l - m_global) * log2e) : 0.0 -> v3
    a.v_sub_f32(3, V(20), 22)
    a.v_mul_f32(3, LIT, 3, lit=0x3FB8AA3B)
    a.v_exp_f32(3, V(3))
    a.v_cndmask_b32(3, IMM(0), 3)
    # l_global = sum(l_l * e_l) -> v21
    a.v_mul_f32(21, V(21), 3)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(23, 21, xm)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_add_f32(21, V(21), 23)
    # Accumulate O_final += e_sp * O_part[sp] in groups of 2 splits (8 dwordx2 loads per wait)
    a.s_mov_b32(13, IMM(0))                # s13 = sp = 0
    a.label("sp2_check")
    a.s_add_u32(14, 13, IMM(2))
    a.s_cmp_le_u32(14, 8)
    a.s_cbranch_scc0("sp1_check")
    for c in range(4):
        a.global_load_dwordx2(24 + c * 2, 1, 2, off=c * 256)
    a.s_add_u32(2, 2, LIT, lit=1024); a.s_addc_u32(3, 3, IMM(0))
    for c in range(4):
        a.global_load_dwordx2(32 + c * 2, 1, 2, off=c * 256)
    a.s_add_u32(2, 2, LIT, lit=1024); a.s_addc_u32(3, 3, IMM(0))
    a.s_lshl_b32(15, 13, IMM(2))           # sp * 4
    a.v_mov_b32(40, 15)
    a.s_add_u32(16, 15, IMM(4))            # (sp + 1) * 4
    a.v_mov_b32(41, 16)
    a.ds_bpermute_b32(42, 40, 3)           # v42 = e_{sp}
    a.ds_bpermute_b32(43, 41, 3)           # v43 = e_{sp+1}
    a.s_waitcnt(0)
    for k in range(8):
        a.v_fmac_f32(12 + k, V(42), 24 + k)
        a.v_fmac_f32(12 + k, V(43), 32 + k)
    a.s_add_u32(13, 13, IMM(2))
    a.s_branch("sp2_check")

    a.label("sp1_check")
    a.s_cmp_lt_u32(13, 8)
    a.s_cbranch_scc0("epilogue")
    for c in range(4):
        a.global_load_dwordx2(24 + c * 2, 1, 2, off=c * 256)
    a.s_lshl_b32(15, 13, IMM(2))
    a.v_mov_b32(40, 15)
    a.ds_bpermute_b32(42, 40, 3)
    a.s_waitcnt(0)
    for k in range(8):
        a.v_fmac_f32(12 + k, V(42), 24 + k)

    a.label("epilogue")
    a.v_rcp_f32(21, V(21))                 # inv_l_global
    for k in range(8):
        a.v_mul_f32(30, LIT, 4 + k, lit=0xBFB8AA3B)
        a.v_exp_f32(30, V(30))
        a.v_add_f32(30, LIT, 30, lit=0x3F800000)
        a.v_rcp_f32(30, V(30))
        a.v_mul_f32(12 + k, V(12 + k), 21)
        a.v_mul_f32(12 + k, V(12 + k), 30)
    for c in range(4):
        a.global_store_dwordx2(1, 12 + c * 2, 6, off=c * 256, glc=1)
    a.s_endpgm()
    return a.resolve()

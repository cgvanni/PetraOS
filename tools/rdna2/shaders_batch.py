"""Shaders: batched prompt processing and mixture of experts."""

from .asm import Asm, IMM, LIT, V, f32_bits, waitcnt_imm
from .shaders_ops import _emit_pair_update, _emit_wave_pair_reduce


def build_rmsnorm_batch_f32():
    """Batched Wave32 dwordx4 RMSNorm across B tokens (grid=(B, 1, 1), local=(32, 1, 1)).
    USER_SGPR=8, TGID_X_EN=1: s[0:1]=X, s[2:3]=w, s[4:5]=Out, s6=N (mult of 128), s7=eps, s8=wgid_x (t).
    VGPRS=1 (16: v0..v11), SGPRS=1 (16: s0..s11)."""
    a = Asm()
    a.s_mul_i32(10, 8, 6)
    a.s_lshl_b32(10, 10, IMM(2))               # s10 = t * N * 4
    a.s_add_u32(0, 0, 10); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(4, 4, 10); a.s_addc_u32(5, 5, IMM(0))
    a.s_mov_b32(9, LIT, lit=512)
    a.v_mov_b32(2, IMM(0))
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(8, IMM(0))
    a.label("sum_loop")
    a.global_load_dwordx4(4, 1, 0)
    a.s_waitcnt(0)
    for k in range(4):
        a.v_fmac_f32(2, V(4 + k), 4 + k)
    a.v_add_nc_u32(1, 9, 1)
    a.s_add_u32(8, 8, LIT, lit=128)
    a.s_cmp_lt_u32(8, 6)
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
    a.s_mov_b32(8, IMM(0))
    a.label("norm_loop")
    a.global_load_dwordx4(4, 1, 0)
    a.global_load_dwordx4(8, 1, 2)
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


def build_add_rmsnorm_batch_f32():
    """Batched Fused Residual Add + dwordx4 RMSNorm across B tokens (grid=(B, 1, 1), local=(32, 1, 1)).
    X[t] += Y[t]; Out[t] = rmsnorm(X[t], w).
    USER_SGPR=10, TGID_X_EN=1: s[0:1]=X, s[2:3]=Y, s[4:5]=w, s[6:7]=Out, s8=N (mult of 128), s9=eps, s10=wgid_x (t).
    VGPRS=1 (16: v0..v11), SGPRS=1 (16: s0..s12)."""
    a = Asm()
    a.s_mul_i32(12, 10, 8)
    a.s_lshl_b32(12, 12, IMM(2))               # s12 = t * N * 4
    a.s_add_u32(0, 0, 12); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 12); a.s_addc_u32(3, 3, IMM(0))
    a.s_add_u32(6, 6, 12); a.s_addc_u32(7, 7, IMM(0))
    a.s_mov_b32(11, LIT, lit=512)
    a.v_mov_b32(2, IMM(0))
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(10, IMM(0))
    a.label("add_sum_loop")
    a.global_load_dwordx4(4, 1, 0)
    a.global_load_dwordx4(8, 1, 2)
    a.s_waitcnt(0)
    for k in range(4):
        a.v_add_f32(4 + k, V(4 + k), 8 + k)
        a.v_fmac_f32(2, V(4 + k), 4 + k)
    a.global_store_dwordx4(1, 4, 0, glc=1)
    a.v_add_nc_u32(1, 11, 1)
    a.s_add_u32(10, 10, LIT, lit=128)
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc1("add_sum_loop")
    a.s_waitcnt(0)
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 2, xm)
        a.s_waitcnt(0)
        a.v_add_f32(2, V(2), 3)
    a.v_cvt_f32_u32(3, 8)
    a.v_rcp_f32(3, V(3))
    a.v_mul_f32(2, V(2), 3)
    a.v_add_f32(2, 9, 2)
    a.v_rsq_f32(2, V(2))
    a.v_lshlrev_b32(1, IMM(4), 0)
    a.s_mov_b32(10, IMM(0))
    a.label("norm_loop")
    a.global_load_dwordx4(4, 1, 0)
    a.global_load_dwordx4(8, 1, 4)
    a.s_waitcnt(0)
    for k in range(4):
        a.v_mul_f32(4 + k, V(4 + k), 2)
        a.v_mul_f32(4 + k, V(4 + k), 8 + k)
    a.global_store_dwordx4(1, 4, 6, glc=1)
    a.v_add_nc_u32(1, 11, 1)
    a.s_add_u32(10, 10, LIT, lit=128)
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc1("norm_loop")
    a.s_endpgm()
    return a.resolve()


def build_add_bias_batch_f32():
    """Batched Bias Add: Y[t, i] += bias[i], grid=(N/32, B, 1), local=(32, 1, 1).
    USER_SGPR=6, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=Y, s[2:3]=bias, s4=row_stride_bytes (N*4), s5=0, s6=wgid_x, s7=wgid_y (t).
    VGPRS=0 (8: v0..v3), SGPRS=1 (16: s0..s9)."""
    a = Asm()
    a.s_mul_i32(8, 7, 4)
    a.s_add_u32(0, 0, 8); a.s_addc_u32(1, 1, IMM(0))
    a.s_lshl_b32(9, 6, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 9, 1)
    a.global_load_dword(2, 1, 0)
    a.global_load_dword(3, 1, 2)
    a.s_waitcnt(0)
    a.v_add_f32(2, V(2), 3)
    a.global_store_dword(1, 2, 0, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_rope_neox_batch_f32():
    """Batched NeoX RoPE across B tokens (in-place Q or fused K -> k_cache[pos0..pos0+B-1]).
    Grid: (n_heads, B, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=in_vec, s[2:3]=out_vec, s[4:5]=cos_base (pos0), s[6:7]=sin_base (pos0),
      s8=head_dim_bytes, s9=half (floats), s10=row_stride_bytes, s11=0, s12=wgid_x (h), s13=wgid_y (t).
    VGPRS=1 (16: v0..v9), SGPRS=2 (24: s0..s15)."""
    a = Asm()
    a.s_mul_i32(14, 13, 10)                    # s14 = t * row_stride_bytes
    a.s_add_u32(0, 0, 14); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 14); a.s_addc_u32(3, 3, IMM(0))
    a.s_lshl_b32(15, 9, IMM(2))                # s15 = half_bytes
    a.s_mul_i32(14, 13, 15)                    # s14 = t * half_bytes
    a.s_add_u32(4, 4, 14); a.s_addc_u32(5, 5, IMM(0))
    a.s_add_u32(6, 6, 14); a.s_addc_u32(7, 7, IMM(0))
    a.s_mul_i32(11, 12, 8)                     # s11 = h * head_dim_bytes
    a.v_mov_b32(1, V(0))
    a.s_mov_b32(13, IMM(0))
    a.label("loop")
    a.v_lshlrev_b32(2, IMM(2), 1)
    a.v_add_nc_u32(3, 11, 2)
    a.v_add_nc_u32(4, 15, 3)
    a.global_load_dword(5, 3, 0)
    a.global_load_dword(6, 4, 0)
    a.global_load_dword(7, 2, 4)
    a.global_load_dword(8, 2, 6)
    a.s_waitcnt(0)
    a.v_mul_f32(9, V(5), 7)
    a.v_mul_f32(2, V(6), 8)
    a.v_sub_f32(9, V(9), 2)
    a.v_mul_f32(5, V(5), 8)
    a.v_fmac_f32(5, V(6), 7)
    a.global_store_dword(3, 9, 2, glc=1)
    a.global_store_dword(4, 5, 2, glc=1)
    a.v_add_nc_u32(1, IMM(32), 1)
    a.s_add_u32(13, 13, IMM(32))
    a.s_cmp_lt_u32(13, 9)
    a.s_cbranch_scc1("loop")
    a.s_endpgm()
    return a.resolve()


def build_flash_gqa_batch_f32():
    """Batched Causal 4-Token-Unrolled Flash-GQA Attention in VRAM for head_dim=128.
    Supports any kv_mul >= 1 (including non-power-of-2 like kv_mul=6 on Qwen2.5-1.5B).
    Token t (wgid_y) attends causally to K/V positions 0 .. pos0 + t (seq_len = pos0 + t + 1).
    Grid: (n_heads, B, 1), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=Q, s[2:3]=K_cache, s[4:5]=V_cache, s[6:7]=Out,
      s8=pos0, s9=kv_stride_bytes (kv_dim*4), s10=kv_mul, s11=inv_sqrt_hd (f32),
      s12=q_stride_bytes (n_heads*512), s13=0, s14=wgid_x (h), s15=wgid_y (t).
    VGPRS=6 (56: v0..v55), SGPRS=2 (24: s0..s21)."""
    a = Asm()
    # Advance Q and Out pointers by t * q_stride_bytes, and compute causal seq_len = pos0 + t + 1
    a.s_mul_i32(20, 15, 12)
    a.s_add_u32(0, 0, 20); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(6, 6, 20); a.s_addc_u32(7, 7, IMM(0))
    a.s_add_u32(8, 8, 15)
    a.s_add_u32(8, 8, IMM(1))                  # s8 = seq_len = pos0 + t + 1
    # kvh = h / kv_mul via small exact integer division loop (kvh < n_kv_heads)
    a.s_mov_b32(16, 14)                        # rem = h
    a.s_mov_b32(17, IMM(0))                    # kvh = 0
    a.label("div_loop")
    a.s_cmp_lt_u32(16, 10)
    a.s_cbranch_scc1("div_done")
    a.s_sub_u32(16, 16, 10)
    a.s_add_u32(17, 17, IMM(1))
    a.s_branch("div_loop")
    a.label("div_done")
    a.s_lshl_b32(14, 14, IMM(9))               # s14 = h * 512
    a.s_lshl_b32(15, 17, IMM(9))               # s15 = kvh * 512
    a.v_lshlrev_b32(3, IMM(4), 0)
    a.v_add_nc_u32(1, 14, 3)                   # v1 = q_off = h*512 + tid*16
    a.v_add_nc_u32(2, 15, 3)                   # v2 = kv_off = kvh*512 + tid*16
    a.global_load_dwordx4(4, 1, 0)             # v[4:7] = q[t, h, tid*4..+3]
    for k in range(4):
        a.v_mov_b32(8 + k, IMM(0))
    a.v_mov_b32(12, LIT, lit=f32_bits(-1e20))
    a.v_mov_b32(13, IMM(0))
    a.s_mov_b32(16, 2); a.s_mov_b32(17, 3)
    a.s_mov_b32(18, 4); a.s_mov_b32(19, 5)
    a.s_mov_b32(14, IMM(0))
    a.s_waitcnt(0)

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
    a.s_waitcnt(waitcnt_imm(vmcnt=4))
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
        a.v_mul_f32(48 + u, 11, 48 + u)
    a.v_max_f32(52, V(12), 48)
    for u in (1, 2, 3):
        a.v_max_f32(52, V(52), 48 + u)
    a.v_sub_f32(53, V(12), 52)
    a.v_mul_f32(53, LIT, 53, lit=0x3FB8AA3B)
    a.v_exp_f32(53, V(53))
    a.v_mul_f32(13, V(13), 53)
    for u in range(4):
        a.v_sub_f32(48 + u, V(48 + u), 52)
        a.v_mul_f32(48 + u, LIT, 48 + u, lit=0x3FB8AA3B)
        a.v_exp_f32(48 + u, V(48 + u))
        a.v_add_f32(13, V(13), 48 + u)
    a.v_mov_b32(12, V(52))
    for k in range(4):
        a.v_mul_f32(8 + k, V(8 + k), 53)
    a.s_waitcnt(0)
    for u in range(4):
        for k in range(4):
            a.v_fmac_f32(8 + k, V(48 + u), 32 + u * 4 + k)
    a.s_add_u32(14, 14, IMM(4))
    a.s_branch("t4_check")

    a.label("t1_check")
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("done")
    a.label("t_loop")
    a.global_load_dwordx4(16, 2, 16)
    a.global_load_dwordx4(20, 2, 18)
    a.s_waitcnt(waitcnt_imm(vmcnt=1))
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
    a.s_waitcnt(0)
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

ARGMAX_PAIRS_WAVES = 32

def build_argmax_pairs_f32():
    """Final argmax over the n pairs written by the argmax GEMV epilogue: one workgroup of 32 waves
    (local_x = 1024). Lane l takes pairs l, l + 1024, ... (4 loads of each array per iteration, one
    wait); pairs with index >= n count as (-1e30, 0). Each wave reduces its lanes, writes the pair to
    LDS, and after s_barrier every wave reduces the 32 wave pairs and writes the index to out_u32[0].
    The buffers must be readable up to the next multiple of 4096 pairs.
    USER_SGPR=7, TGID_X_EN=0, LDS 256 B (LDS_SIZE=1): s[0:1]=vals, s[2:3]=idx, s[4:5]=out_u32, s6=n.
    VGPRS=3 (32: v0..v25), SGPRS=1 (16: s0..s9)."""
    a = Asm()
    a.v_mov_b32(1, V(0))                   # v1 = i = local id
    a.v_mov_b32(2, LIT, lit=f32_bits(-1e30))
    a.v_mov_b32(3, IMM(0))
    a.v_mov_b32(20, LIT, lit=f32_bits(-1e30))
    a.v_mov_b32(21, 6)                     # v21 = n
    a.s_mov_b32(8, IMM(0))                 # s8 = base
    a.label("loop")
    for u in range(4):
        if u == 0:
            a.v_mov_b32(8, V(1))
        else:
            a.v_add_nc_u32(8 + u, LIT, 1, lit=u * 1024)
        a.v_lshlrev_b32(12 + u, IMM(2), 8 + u)
        a.global_load_dword(16 + u, 12 + u, 0)
        a.global_load_dword(22 + u, 12 + u, 2)
    a.s_waitcnt(0)
    for u in range(4):                     # ascending index order
        a.v_cmp_lt_u32(V(8 + u), 21)       # vcc = i < n
        a.v_cndmask_b32(16 + u, V(20), 16 + u)
        a.v_cndmask_b32(22 + u, IMM(0), 22 + u)
        _emit_pair_update(a, 16 + u, 22 + u, 7)
    a.v_add_nc_u32(1, LIT, 1, lit=4096)
    a.s_add_u32(8, 8, LIT, lit=4096)
    a.s_cmp_lt_u32(8, 6)
    a.s_cbranch_scc1("loop")
    _emit_wave_pair_reduce(a)
    a.v_lshrrev_b32(4, IMM(5), 0)          # wave index
    a.v_lshlrev_b32(4, IMM(2), 4)
    a.ds_write_b32(4, 2, 0)
    a.ds_write_b32(4, 3, 128)
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    a.s_barrier()
    a.v_and_b32(4, IMM(31), 0)             # lane = wave index whose pair this lane reads
    a.v_lshlrev_b32(4, IMM(2), 4)
    a.ds_read_b32(2, 4, 0)
    a.ds_read_b32(3, 4, 128)
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    _emit_wave_pair_reduce(a)
    a.v_mov_b32(4, IMM(0))
    a.global_store_dword(4, 3, 4, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_moe_topk_route_f32():
    """1-Wave32 GPU MoE Top-K Router (E <= 256, Kexp <= 16, 0 LDS).
    Selects Top-Kexp expert indices (deterministic lowest-index tie-break), computes normalized
    softmax weights over the selected Top-Kexp logits, and optionally appends shared-expert weight
    at out_wts[Kexp] (shexp_flag: 0=none, 1=1.0f, 2=sigmoid(logits[E])).
    Writes out_idx[0..Kexp-1] (u32) and out_wts[0..31] (f32, 128 B).
    USER_SGPR=9, TGID_X_EN=0:
      s[0:1]=logits, s[2:3]=out_idx, s[4:5]=out_wts, s6=E (<=256), s7=Kexp (<=16), s8=shexp_flag.
    VGPRS=1 (16: v0..v15), SGPRS=1 (16: s0..s11)."""
    a = Asm()
    a.v_mov_b32(5, LIT, lit=f32_bits(-1e30)) # v5 = -1e30f
    a.v_mov_b32(6, IMM(0))                   # v6 = 0 (also +0.0f and lane-0 bpermute addr)
    a.v_mov_b32(7, 6)                        # v7 = E (from s6)
    # Load up to 256 logits (8 per lane) into v[8..15] with bounds-clamped address
    for g in range(8):
        if g == 0:
            a.v_mov_b32(1, V(0))
        elif g * 32 <= 64:
            a.v_add_nc_u32(1, IMM(g * 32), 0)
        else:
            a.v_add_nc_u32(1, LIT, 0, lit=g * 32)
        a.v_lshlrev_b32(2, IMM(2), 1)
        a.v_cmp_lt_u32(V(1), 7)
        a.v_cndmask_b32(2, V(6), 2)
        a.global_load_dword(8 + g, 2, 0)
    a.s_waitcnt(0)
    # Mask out-of-bounds entries (idx >= E) to -1e30f
    for g in range(8):
        if g == 0:
            a.v_mov_b32(1, V(0))
        elif g * 32 <= 64:
            a.v_add_nc_u32(1, IMM(g * 32), 0)
        else:
            a.v_add_nc_u32(1, LIT, 0, lit=g * 32)
        a.v_cmp_lt_u32(V(1), 7)
        a.v_cndmask_b32(8 + g, V(5), 8 + g)

    # Top-Kexp iterative argmax loop: s9 = k, s10 = k * 4
    a.s_mov_b32(9, IMM(0))
    a.s_mov_b32(10, IMM(0))
    a.label("topk_loop")
    a.v_mov_b32(1, V(8))                     # v1 = best_val
    a.v_mov_b32(2, V(0))                     # v2 = best_idx
    for g in range(1, 8):
        if g * 32 <= 64:
            a.v_add_nc_u32(3, IMM(g * 32), 0)
        else:
            a.v_add_nc_u32(3, LIT, 0, lit=g * 32)
        a.v_cmp_gt_f32(V(8 + g), 1)
        a.v_cndmask_b32(1, V(1), 8 + g)
        a.v_cndmask_b32(2, V(2), 3)
    # Wave32 butterfly max reduction with deterministic lowest-index tie-breaking
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(3, 1, xm)
        a.ds_swizzle_b32_xor(4, 2, xm)
        a.s_waitcnt(0)
        a.v_cmp_gt_f32(V(3), 1)
        a.v_cndmask_b32(1, V(1), 3)
        a.v_cndmask_b32(2, V(2), 4)
        a.v_cmp_lt_u32(V(4), 2)
        a.v_cndmask_b32(4, V(2), 4)
        a.v_cmp_eq_u32(V(3), 1)
        a.v_cndmask_b32(2, V(2), 4)
    # Broadcast lane 0's exact (best_val, best_idx) to all 32 lanes
    a.ds_bpermute_b32(1, 6, 1)
    a.ds_bpermute_b32(2, 6, 2)
    a.s_waitcnt(0)
    a.v_mov_b32(3, 10)                       # v3 = k * 4
    a.global_store_dword(3, 2, 2, glc=1)     # out_idx[k] = best_idx
    a.global_store_dword(3, 1, 4, glc=1)     # out_wts[k] = best_val (temp raw logit)
    # Mask out winning slot in v[8..15]
    for g in range(8):
        if g == 0:
            a.v_mov_b32(3, V(0))
        elif g * 32 <= 64:
            a.v_add_nc_u32(3, IMM(g * 32), 0)
        else:
            a.v_add_nc_u32(3, LIT, 0, lit=g * 32)
        a.v_cmp_eq_u32(V(3), 2)
        a.v_cndmask_b32(8 + g, V(8 + g), 5)
    a.s_add_u32(10, 10, IMM(4))
    a.s_add_u32(9, 9, IMM(1))
    a.s_cmp_lt_u32(9, 7)
    a.s_cbranch_scc1("topk_loop")
    a.s_waitcnt(0)

    # Softmax over Top-Kexp raw logits in out_wts[0..Kexp-1]
    a.v_mov_b32(7, 7)                        # v7 = Kexp (from s7)
    a.v_lshlrev_b32(3, IMM(2), 0)            # v3 = lane * 4
    a.v_cmp_lt_u32(V(0), 7)
    a.v_cndmask_b32(4, V(6), 3)              # v4 = (lane < Kexp) ? lane*4 : 0
    a.global_load_dword(1, 4, 4)             # v1 = top_logit[safe_lane]
    a.s_waitcnt(0)
    a.ds_bpermute_b32(2, 6, 1)               # v2 = max_logit (lane 0)
    a.s_waitcnt(0)
    a.v_sub_f32(1, V(1), 2)
    a.v_mul_f32(1, LIT, 1, lit=0x3FB8AA3B)   # * LOG2E
    a.v_exp_f32(1, V(1))
    a.v_cmp_lt_u32(V(0), 7)
    a.v_cndmask_b32(1, V(6), 1)              # 0.0f for lane >= Kexp
    a.v_mov_b32(2, V(1))
    for xm in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(4, 2, xm)
        a.s_waitcnt(0)
        a.v_add_f32(2, V(2), 4)
    a.v_rcp_f32(2, V(2))
    a.v_mul_f32(1, V(1), 2)                  # v1 = normalized top_w[lane]

    # Optional shared-expert weight at lane == Kexp
    a.s_cmp_eq_u32(8, IMM(0))
    a.s_cbranch_scc1("store_wts")
    a.s_cmp_eq_u32(8, IMM(1))
    a.s_cbranch_scc1("shexp_one")
    a.s_lshl_b32(11, 6, IMM(2))              # s11 = E * 4
    a.s_load_dword(11, 0, 11)                # s11 = logits[E]
    a.s_waitcnt(0)
    a.v_mov_b32(2, 11)
    a.v_mul_f32(2, LIT, 2, lit=0xBFB8AA3B)   # -logits[E] * LOG2E
    a.v_exp_f32(2, V(2))
    a.v_add_f32(2, LIT, 2, lit=0x3F800000)
    a.v_rcp_f32(2, V(2))                     # v2 = sigmoid(logits[E])
    a.s_branch("shexp_insert")
    a.label("shexp_one")
    a.v_mov_b32(2, LIT, lit=0x3F800000)      # v2 = 1.0f
    a.label("shexp_insert")
    a.v_cmp_eq_u32(V(0), 7)
    a.v_cndmask_b32(1, V(1), 2)
    a.label("store_wts")
    a.global_store_dword(3, 1, 4, glc=1)     # store out_wts[0..31] (128 B)
    a.s_endpgm()
    return a.resolve()


def build_iq4_xs_moe_gemv_x4():
    """2D Indirect MoE IQ4_XS GEMV (grid_x = Mp/32, grid_y = Kexp):
    Reads e = idx[wgid_y] in VRAM, indexes contiguous expert stack W_q4 + e*q4_stride, W_sc + e*sc_stride,
    and writes y + wgid_y*(M_pad*4). Enables 100% GPU-resident MoE without CPU routing sync.
    USER_SGPR=16, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=W_q4_base, s[2:3]=W_sc_base, s[4:5]=x, s[6:7]=y_base, s[8:9]=idx_va, s[10:11]=lut_va,
      s12=nb, s13=M_pad*4, s14=q4_exp_stride, s15=sc_exp_stride, s16=wgid_x, s17=wgid_y.
    VGPRS=3 (32: v0..v31), SGPRS=5 (48: s0..s47)."""
    a = Asm()
    # Fetch expert index e = idx_va[wgid_y] while loading LUT and computing addresses
    a.s_lshl_b32(18, 17, IMM(2))             # s18 = wgid_y * 4
    a.s_load_dword(18, 8, 18)                # s18 = e
    a.v_and_b32(4, IMM(15), 0)
    a.v_lshlrev_b32(4, IMM(2), 4)
    a.global_load_dword(15, 4, 10)           # v15 = LUT[lane & 15]
    a.s_mul_i32(19, 17, 13)                  # s19 = wgid_y * M_pad * 4
    a.s_add_u32(6, 6, 19); a.s_addc_u32(7, 7, IMM(0))
    a.s_lshl_b32(19, 16, IMM(7))             # s19 = wgid_x * 128
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 19, 1)                 # v1 = m * 4
    a.v_lshlrev_b32(7, IMM(2), 1)            # v7 = m * 16
    a.s_waitcnt(0)                           # s18=e and v15=LUT ready
    a.s_mul_i32(19, 18, 14)                  # s19 = e * q4_exp_stride
    a.s_add_u32(0, 0, 19); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(19, 18, 15)                  # s19 = e * sc_exp_stride
    a.s_add_u32(2, 2, 19); a.s_addc_u32(3, 3, IMM(0))
    a.s_mov_b32(8, 12)                       # s8 = nb
    a.s_mov_b32(9, 13)                       # s9 = M_pad * 4
    a.s_lshl_b32(13, 9, IMM(2))              # s13 = M_pad * 16
    a.v_mov_b32(2, IMM(0))
    a.s_mov_b32(15, IMM(0))                  # s15 = b_done = 0
    a.s_mov_b32(10, IMM(0))                  # s10 = b_load = 0
    a.s_mov_b32(14, IMM(0))                  # s14 = x_off = 0

    def emit_load_A():
        a.s_load_dwordx16(16, 4, 14, 0)
        a.s_add_u32(12, 14, IMM(64))
        a.s_load_dwordx16(32, 4, 12, 0)
        a.global_load_dwordx4(8, 7, 0, 0)
        a.global_load_dword(0, 1, 2, 0)
        a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(14, 12, IMM(64))
        a.s_add_u32(10, 10, IMM(1))

    def emit_load_B():
        a.s_load_dwordx16(48, 4, 14, 0)
        a.s_add_u32(12, 14, IMM(64))
        a.s_load_dwordx16(64, 4, 12, 0)
        a.global_load_dwordx4(32, 7, 0, 0)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(14, 12, IMM(64))
        a.s_add_u32(10, 10, IMM(1))

    def emit_comp(v_q4, v_sc_f32, s_x):
        a.v_mov_b32(3, IMM(0))
        for half in range(2):
            for sub_w in range(2):
                vr = v_q4 + half * 2 + sub_w
                for nib in range(8):
                    va = 16 + sub_w * 8 + nib
                    if nib == 0:
                        a.v_lshlrev_b32(va, IMM(2), vr)
                        a.v_and_b32(va, IMM(60), va)
                    elif nib == 7:
                        a.v_lshrrev_b32(va, IMM(28), vr)
                        a.v_lshlrev_b32(va, IMM(2), va)
                    else:
                        a.v_lshrrev_b32(va, IMM(nib * 4 - 2), vr)
                        a.v_and_b32(va, IMM(60), va)
            for i in range(16):
                a.ds_bpermute_b32(16 + i, 16 + i, 15)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
            for i in range(16):
                a.v_fmac_f32(3, s_x + half * 16 + i, 16 + i)
        a.v_fmac_f32(2, V(v_sc_f32), 3)

    emit_load_A()
    a.label("pipe_loop")
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load_B()
    a.s_waitcnt(waitcnt_imm(vmcnt=1))
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    a.v_lshlrev_b32(6, IMM(16), 0)
    a.v_and_b32(36, LIT, 0, lit=0xFFFF0000)
    emit_comp(8, 6, 16)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc0("store")

    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load_A()
    a.s_waitcnt(waitcnt_imm(vmcnt=2))
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(32, 36, 48)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_q4_k32_moe_gemv_x4():
    """2D Indirect MoE Q4_K down-projection GEMV (grid_x = Mp/32, grid_y = Kexp):
    Reads e = idx[wgid_y], offsets W_q4/W_sc by e, reads expert input x_base + wgid_y*(nb*128),
    and writes y_base + wgid_y*(M_pad*4).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=W_q4_base, s[2:3]=W_sc_base, s[4:5]=x_base, s[6:7]=y_base, s[8:9]=idx_va,
      s10=nb, s11=M_pad*4, s12=q4_exp_stride, s13=sc_exp_stride, s14=wgid_x, s15=wgid_y.
    VGPRS=1 (16: v0..v13), SGPRS=5 (48: s0..s47)."""
    a = Asm()
    a.s_lshl_b32(16, 15, IMM(2))             # s16 = wgid_y * 4
    a.s_load_dword(16, 8, 16)                # s16 = e
    a.s_lshl_b32(17, 10, IMM(7))             # s17 = nb * 128 = x_stride_bytes
    a.s_mul_i32(17, 15, 17)                  # s17 = wgid_y * x_stride_bytes
    a.s_add_u32(4, 4, 17); a.s_addc_u32(5, 5, IMM(0))
    a.s_mul_i32(17, 15, 11)                  # s17 = wgid_y * M_pad * 4
    a.s_add_u32(6, 6, 17); a.s_addc_u32(7, 7, IMM(0))
    a.s_lshl_b32(17, 14, IMM(7))             # s17 = wgid_x * 128
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 17, 1)                 # v1 = m * 4
    a.v_lshlrev_b32(7, IMM(2), 1)            # v7 = m * 16
    a.s_waitcnt(0)                           # s16 = e ready
    a.s_mul_i32(17, 16, 12)
    a.s_add_u32(0, 0, 17); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(17, 16, 13)
    a.s_add_u32(2, 2, 17); a.s_addc_u32(3, 3, IMM(0))
    a.s_mov_b32(8, 10)                       # s8 = nb
    a.s_mov_b32(9, 11)                       # s9 = M_pad * 4
    a.s_lshl_b32(13, 9, IMM(2))              # s13 = M_pad * 16
    a.v_mov_b32(2, IMM(0))
    a.s_mov_b32(15, IMM(0))                  # s15 = b_done = 0
    a.s_mov_b32(14, IMM(0))                  # s14 = b_load = 0
    a.s_mov_b32(11, IMM(0))                  # s11 = x_off = 0

    def emit_load(v_q4, v_sc, s_x):
        a.s_load_dwordx16(s_x, 4, 11)
        a.s_add_u32(12, 11, IMM(64))
        a.s_load_dwordx16(s_x + 16, 4, 12)
        a.global_load_dwordx4(v_q4, 7, 0)
        a.global_load_dword(v_sc, 1, 2)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(11, 12, IMM(64))
        a.s_add_u32(14, 14, IMM(1))

    def emit_comp(v_q4, v_sc, s_x):
        a.v_mov_b32(3, IMM(0))
        a.v_lshlrev_b32(6, IMM(16), v_sc)
        a.v_and_b32(18, LIT, v_sc, lit=0xFFFF0000)
        a.v_mov_b32(5, s_x)
        for w_i in range(4):
            vr = v_q4 + w_i
            for nib in range(8):
                k = w_i * 8 + nib
                sx = s_x + k
                if k > 0:
                    a.v_add_f32(5, sx, 5)
                if nib == 0:
                    a.v_and_b32(4, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(4, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(4, IMM(nib * 4), vr)
                    a.v_and_b32(4, IMM(15), 4)
                a.v_cvt_f32_u32(4, V(4))
                a.v_fmac_f32(3, sx, 4)
        a.v_fmac_f32(2, V(6), 3)
        a.v_fmac_f32(2, V(18), 5)

    emit_load(8, 12, 16)
    a.label("pipe_loop")
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(13, 17, 48)
    a.s_waitcnt(waitcnt_imm(vmcnt=2))
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    emit_comp(8, 12, 16)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc0("store")

    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(8, 12, 16)
    a.s_waitcnt(waitcnt_imm(vmcnt=2))
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(13, 17, 48)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_moe_reduce_f32():
    """Weighted sum of K expert output vectors in VRAM, issuing up to 8 (weight, out) loads per wait:
       out[i] = sum_{k=0..count-1} weights[k] * outs_flat[k * stride_floats + i].
    USER_SGPR=8, TGID_X_EN=1:
      s[0:1]=outs_flat, s[2:3]=weights, s[4:5]=out_dst, s6=count, s7=stride_bytes, s8=wgid_x.
    VGPRS=1 (16: v0..v10), SGPRS=2 (24: s0..s18)."""
    a = Asm()
    nb = 8
    a.s_lshl_b32(9, 8, IMM(7))             # s9 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)          # v1 = lane * 4
    a.v_add_nc_u32(1, 9, 1)                # v1 = i * 4
    a.v_mov_b32(2, IMM(0))                 # v2 = acc = 0.0
    a.s_mov_b32(9, 6)                      # s9 = experts remaining
    a.s_mov_b32(10, IMM(0))                # s10 = weight byte offset
    a.label("grp")
    a.s_cmp_eq_u32(9, IMM(0))
    a.s_cbranch_scc1("done")
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("ld_end")
        a.s_load_dword(11 + k, 2, 10)          # s[11+k] = weights[k]
        a.global_load_dword(3 + k, 1, 0)       # v[3+k] = outs_flat[k, i]
        a.s_add_u32(0, 0, 7); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(10, 10, IMM(4))
    a.label("ld_end")
    a.s_waitcnt(0)
    for k in range(nb):
        a.s_cmp_le_u32(9, IMM(k))
        a.s_cbranch_scc1("acc_end")
        a.v_fmac_f32(2, 11 + k, 3 + k)         # acc += weights[k] * v[3+k]
    a.label("acc_end")
    a.s_cmp_le_u32(9, IMM(nb))
    a.s_cbranch_scc1("done")
    a.s_sub_u32(9, 9, IMM(nb))
    a.s_branch("grp")
    a.label("done")
    a.global_store_dword(1, 2, 4, glc=1)
    a.s_endpgm()
    return a.resolve()
